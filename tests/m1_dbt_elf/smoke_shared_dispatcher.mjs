import assert from 'node:assert/strict';
import { copyFile, mkdtemp, readFile, rm, writeFile } from 'node:fs/promises';
import { basename, dirname, join, resolve } from 'node:path';
import { tmpdir } from 'node:os';
import { pathToFileURL } from 'node:url';

import { launchChrome } from '../../tools/chrome_harness/cdp_client.mjs';
import { calibrateHost, scaleTimeoutBudget, summarizeWorkerBalance } from '../../tools/chrome_harness/perf_standard.mjs';
import { startServer } from '../../tools/chrome_harness/serve.mjs';

const [runtime, arm32, arm64, ...flags] = process.argv.slice(2);
assert(runtime && arm32 && arm64 && flags.every(flag => ['--chrome', '--native-pool'].includes(flag)),
  'Expected the shared Emscripten module, ARM32 and ARM64 fixtures, and optionally --chrome and --native-pool');

async function run(create, fixtures, print, nativePool = false, timerTest = nativePool) {
  // The timer test needs a prestarted pthread while the pool's exits are still queued.
  const module = await create({ noInitialRun: true, print, printErr: print,
    waDbtNativeWorkerCount: (nativePool ? 4 : 0) + Number(timerTest) });
  if (!(module.wasmMemory.buffer instanceof SharedArrayBuffer)) {
    throw new Error('Expected a shared Wasm dispatcher');
  }
  module.waAppDataIsPreference = path => path.startsWith('/tmp/wa-shared-mapping-') && path.endsWith('.blk');
  module.FS.writeFile('/arm32.so', fixtures[0]);
  module.FS.writeFile('/arm64.so', fixtures[1]);
  module.FS.mkdir('/system');
  module.FS.writeFile('/system/wa-platform', 'MEMF');
  let rejectedWrites = 0;
  if (nativePool) {
    const write = module.FS.write;
    module.FS.write = function(stream, buffer, offset, length, position, canOwn) {
      if (stream.path === '/tmp/wa-pool-sequential' && (position ?? stream.position) === 128 * 1024) {
        ++rejectedWrites;
        throw new RangeError('Simulated MEMFS allocation failure');
      }
      return write.call(this, stream, buffer, offset, length, position, canOwn);
    };
  }
  const cases = nativePool ? [['--native-pool', '/arm64.so', '0'], ['--native-pool', '/arm64.so', '4']]
    : [['/arm32.so', '/arm64.so', '/arm32.wasm', '/arm64.wasm']];
  if (timerTest) cases.push(['--native-timers', '/arm64.so']);
  for (const args of cases) {
    const status = module.callMain(args);
    if (status !== 0) throw new Error(`Dispatcher tests exited with ${status}`);
  }
  if (nativePool && module.FS.readFile('/system/wa-platform', { encoding: 'utf8' }) !== 'MEoe') {
    throw new Error('MEMFS writes made by guest workers were not visible to the owner');
  }
  if (nativePool && module.FS.streams.some(stream => stream?.path === '/system/wa-platform')) {
    throw new Error('A guest close left a MEMFS stream open');
  }
  if (nativePool) {
    const sequential = module.FS.readFile('/tmp/wa-pool-sequential');
    if (rejectedWrites !== 1 || sequential.length !== 80 * 1024 + 1 || sequential.at(-1) !== 103 ||
        sequential.subarray(2048, -1).some(byte => byte !== 0)) {
      throw new Error('The fallible owner write changed file contents or the worker cursor');
    }
  }
}

if (!flags.length) {
  const { default: create } = await import(pathToFileURL(resolve(runtime)));
  await run(create, await Promise.all([readFile(arm32), readFile(arm64)]), console.log, false, true);
} else {
  const root = await mkdtemp(join(process.env.WA_REPORT_DIR ?? tmpdir(), 'dispatcher-chrome-'));
  const moduleName = basename(runtime);
  const wasmName = moduleName.replace(/\.mjs$/, '.wasm');
  const nativePool = flags.includes('--native-pool');
  let server, browser;
  try {
    await Promise.all([
      copyFile(runtime, join(root, moduleName)),
      copyFile(join(dirname(runtime), wasmName), join(root, wasmName)),
      copyFile(arm32, join(root, 'arm32.so')),
      copyFile(arm64, join(root, 'arm64.so')),
      writeFile(join(root, 'index.html'), nativePool ? `<!doctype html><script type="module">
        const worker = new Worker('./foreground.mjs', { type: 'module' });
        worker.onmessage = ({ data }) => globalThis.result = data;
        worker.onerror = event => globalThis.result = { ok: false, error: event.message };
      </script>` : '<!doctype html><script type="module" src="./foreground.mjs"></script>'),
      writeFile(join(root, 'foreground.mjs'), `
        import create from ${JSON.stringify(`./${moduleName}`)};
        const logs = [];
        const run = ${run.toString()};
        const publish = result => ${nativePool ? 'postMessage(result)' : 'globalThis.result = result'};
        try {
          const fixtures = await Promise.all(['arm32.so', 'arm64.so'].map(async path =>
            new Uint8Array(await (await fetch(path)).arrayBuffer())));
          await run(create, fixtures, line => logs.push(line), ${nativePool});
          publish({ ok: true, logs });
        } catch (error) {
          publish({ ok: false, error: String(error), logs });
        }
      `),
    ]);
    server = await startServer({ root });
    browser = await launchChrome({ buildDir: root });
    const { cdp } = browser;
    const { product } = await cdp.send('Browser.getVersion');
    const { targetId } = await cdp.send('Target.createTarget', { url: 'about:blank' });
    const { sessionId } = await cdp.send('Target.attachToTarget', { targetId, flatten: true });
    const exceptions = [];
    const attach = { autoAttach: true, waitForDebuggerOnStart: true, flatten: true,
      filter: [{ type: 'worker' }] };
    cdp.on('Runtime.exceptionThrown', ({ exceptionDetails }) => {
      exceptions.push(exceptionDetails.exception?.description ?? exceptionDetails.text);
    });
    cdp.on('Target.attachedToTarget', ({ sessionId: child }) => {
      void (async () => {
        await cdp.send('Runtime.enable', {}, child);
        await cdp.send('Target.setAutoAttach', attach, child);
        await cdp.send('Runtime.runIfWaitingForDebugger', {}, child);
      })().catch(error => exceptions.push(error.message));
    });
    await cdp.send('Target.setAutoAttach', attach, sessionId);
    await cdp.send('Page.enable', {}, sessionId);
    const hostContention = calibrateHost();
    await cdp.send('Page.navigate', { url: server.origin }, sessionId);
    const report = await cdp.waitFor(sessionId, 'globalThis.result', scaleTimeoutBudget(60_000, hostContention.hostScale));
    const pools = report.logs.filter(line => line.startsWith('pool ')).map(line => {
      const [, count, elapsed, telemetry] = line.match(/^pool (\d+) ([\d.]+) (.+)$/);
      return { count: Number(count), elapsedMs: Number(elapsed), ...JSON.parse(telemetry) };
    });
    const relayLog = report.logs.find(line => line.startsWith('relay '));
    const relay = relayLog && JSON.parse(relayLog.slice('relay '.length));
    const nestedLog = report.logs.find(line => line.startsWith('nested '));
    const nested = nestedLog && JSON.parse(nestedLog.slice('nested '.length));
    const affinityPrefix = 'callback-affinity ';
    const affinityLog = report.logs.find(line => line.startsWith(affinityPrefix));
    const callbackAffinity = affinityLog && JSON.parse(affinityLog.slice(affinityPrefix.length));
    const fileIoLog = report.logs.find(line => line.startsWith('file-io '));
    const fileIo = fileIoLog && JSON.parse(fileIoLog.slice('file-io '.length));
    const platformIoLog = report.logs.find(line => line.startsWith('platform-io '));
    const platformIo = platformIoLog && JSON.parse(platformIoLog.slice('platform-io '.length));
    const bufferedIoLog = report.logs.find(line => line.startsWith('buffered-io '));
    const bufferedIo = bufferedIoLog && JSON.parse(bufferedIoLog.slice('buffered-io '.length));
    const observersLog = report.logs.find(line => line.startsWith('memfs-observers '));
    const observers = observersLog && JSON.parse(observersLog.slice('memfs-observers '.length));
    const accessStats = prefix => report.logs.filter(line => line.startsWith(prefix))
      .map(line => JSON.parse(line.slice(prefix.length)));
    const accessFills = accessStats('access-fill ');
    const accessWarms = accessStats('access-warm ');
    const metadataFills = accessStats('metadata-fill ');
    const metadataWarms = accessStats('metadata-warm ');
    const consoleIo = accessStats('console-io ')[0];
    const burstLog = report.logs.find(line => line.startsWith('bursts '));
    const burstTurns = burstLog && JSON.parse(burstLog.slice('bursts '.length));
    const speedup = pools.length === 2 ? pools[0].elapsedMs / pools[1].elapsedMs : undefined;
    const workerBalance = pools[1] ? summarizeWorkerBalance(pools[1].workers) : undefined;
    const bufferedForegroundHandoffs = bufferedIo && platformIo && Object.entries(bufferedIo.handoffs)
      .reduce((total, [symbol, count]) => total + count - (platformIo.handoffs[symbol] ?? 0), 0);
    if (relay) {
      relay.foregroundHandoffs = Object.entries(relay.handoffs)
        .reduce((total, [symbol, count]) => total + count - (pools[1].handoffs[symbol] ?? 0), 0);
    }
    let failure;
    try {
      assert(report.ok, report.error);
      if (nativePool) {
        assert.deepEqual(exceptions, []);
        assert.equal(pools[1].peakExecuting, 4);
        assert.equal(workerBalance?.activeWorkers, 4);
        assert.deepEqual(relay.handoffs, pools[1].handoffs, 'The 12-thread relay should make zero foreground handoffs');
        const callback = 'callback:wa_test_pool_callback';
        assert.deepEqual(nested?.handoffs, { ...relay.handoffs, [callback]: relay.handoffs[callback] + 1 },
          'The nested calls should hand off only the foreground callback');
        const callbackHandoffs = callbackAffinity.handoffs[callback] - nested.handoffs[callback];
        assert(callbackHandoffs >= 2 && callbackHandoffs <= 12, 'Each group should hand off its first callback');
        assert.deepEqual(callbackAffinity.handoffs, { ...nested.handoffs, [callback]: nested.handoffs[callback] + callbackHandoffs });
        assert.deepEqual(fileIo?.handoffs, callbackAffinity.handoffs,
          'Virtual FD and mounted VFS operations should make zero foreground handoffs');
        const platformHandoffs = { ...platformIo?.handoffs };
        // A replacing dup or close may have to publish pending writes, depending
        // on whether the asynchronous flush has already run.
        for (const symbol of ['platform-fd:dup2', 'platform-fd:close']) {
          assert((platformHandoffs[symbol] ?? 0) <= 1);
          delete platformHandoffs[symbol];
        }
        assert.deepEqual(platformHandoffs, {
          ...fileIo.handoffs, 'filesystem:access': 2, 'filesystem:stat': 1, 'filesystem:open': 1,
          'platform-fd:fcntl': 1,
        }, 'MEMFS data, stat and seek should complete without foreground handoffs');
        assert.deepEqual(bufferedIo?.handoffs, platformIo.handoffs,
          'Concurrent MEMFS appends, sequential writes, reads and seeks should make zero handoffs');
        assert((observers?.handoffs['platform-fd:write'] ?? 0) > (bufferedIo.handoffs['platform-fd:write'] ?? 0),
          'A write beyond reserved capacity should go through the owner');
        assert.equal(accessFills.length, 10);
        assert.equal(accessWarms.length, accessFills.length);
        let previous = observers.handoffs;
        const secondPathInvalidated = new Set([0, 6, 8]);
        for (const [i, { handoffs }] of accessFills.entries()) {
          const expected = {
            ...previous, 'filesystem:access': (previous['filesystem:access'] ?? 0) + 2,
          };
          if (secondPathInvalidated.has(i)) expected['filesystem:faccessat'] = (previous['filesystem:faccessat'] ?? 0) + 1;
          assert.deepEqual(handoffs, expected, `Expected the affected access probes to refill at step ${i}`);
          assert.deepEqual(accessWarms[i].handoffs, handoffs, `Repeated access probes handed off at step ${i}`);
          previous = handoffs;
        }
        assert.deepEqual(consoleIo?.handoffs, previous, 'Writes to the console should make zero foreground handoffs');
        assert.equal(metadataFills.length, 5);
        assert.equal(metadataWarms.length, metadataFills.length);
        for (const [i, { handoffs }] of metadataWarms.entries()) {
          assert.deepEqual(handoffs, metadataFills[i].handoffs,
            `Cached directory and stat calls on eight guest threads handed off at step ${i}`);
        }
        for (const line of ['Native worker stderr', 'Native worker stdout']) {
          assert.equal(report.logs.filter(log => log === line).length, 8);
        }
        assert(report.logs.includes('Native worker timer handoff passed'));
        assert(workerBalance.minToMaxBalance > 0.90,
          `Worker instruction balance was ${(workerBalance.minToMaxBalance * 100).toFixed(1)}%`);
        assert(speedup >= 3.85, `Expected 3.85x speedup, measured ${speedup.toFixed(2)}x`);
      }
    } catch (error) {
      failure = error;
    }
    console.log(JSON.stringify({ chrome: product, hostContention, ...report, ok: !failure, error: failure?.message,
      exceptions, pools, workerBalance, speedup, relay, nested, callbackAffinity, fileIo, platformIo, bufferedIo, observers,
      bufferedForegroundHandoffs,
      accessFills: accessFills.map(sample => sample.handoffs), accessWarms: accessWarms.map(sample => sample.handoffs),
      metadataFills: metadataFills.map(sample => sample.handoffs), metadataWarms: metadataWarms.map(sample => sample.handoffs),
      consoleIo: consoleIo?.handoffs, burstTurns }, null, 2));
    if (failure) throw failure;
  } finally {
    try {
      await Promise.all([browser?.close(), server?.close()]);
    } finally {
      await rm(root, { recursive: true, force: true });
    }
  }
}
