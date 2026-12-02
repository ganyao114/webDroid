import assert from 'node:assert/strict';
import { copyFile, mkdtemp, readFile, rm, writeFile } from 'node:fs/promises';
import { basename, dirname, join, resolve } from 'node:path';
import { tmpdir } from 'node:os';
import { pathToFileURL } from 'node:url';

import { launchChrome } from '../../tools/chrome_harness/cdp_client.mjs';
import { calibrateHost, scaleTimeoutBudget, summarizeWorkerBalance } from '../../tools/chrome_harness/perf_standard.mjs';
import { startServer } from '../../tools/chrome_harness/serve.mjs';

const [runtime, arm32, arm64, mode] = process.argv.slice(2);
assert(runtime && arm32 && arm64 && (!mode || ['--chrome', '--native-pool'].includes(mode)),
  'Expected the shared Emscripten module, ARM32 and ARM64 fixtures, and optionally --chrome or --native-pool');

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
  const cases = nativePool ? [['--native-pool', '/arm64.so', '0'], ['--native-pool', '/arm64.so', '4']]
    : [['/arm32.so', '/arm64.so', '/arm32.wasm', '/arm64.wasm']];
  if (timerTest) cases.push(['--native-timers', '/arm64.so']);
  for (const args of cases) {
    const status = module.callMain(args);
    if (status !== 0) throw new Error(`Dispatcher tests exited with ${status}`);
  }
}

if (!mode) {
  const { default: create } = await import(pathToFileURL(resolve(runtime)));
  await run(create, await Promise.all([readFile(arm32), readFile(arm64)]), console.log, false, true);
} else {
  const root = await mkdtemp(join(process.env.WA_REPORT_DIR ?? tmpdir(), 'dispatcher-chrome-'));
  const moduleName = basename(runtime);
  const wasmName = moduleName.replace(/\.mjs$/, '.wasm');
  const nativePool = mode === '--native-pool';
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
    const residencyLog = report.logs.find(line => line.startsWith('residency '));
    const residency = residencyLog && JSON.parse(residencyLog.slice('residency '.length));
    const accessLog = report.logs.find(line => line.startsWith('access '));
    const access = accessLog && JSON.parse(accessLog.slice('access '.length));
    const speedup = pools.length === 2 ? pools[0].elapsedMs / pools[1].elapsedMs : undefined;
    const workerBalance = pools[1] ? summarizeWorkerBalance(pools[1].workers) : undefined;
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
        assert(workerBalance.minToMaxBalance >= 0.7,
          `Worker instruction balance was ${(workerBalance.minToMaxBalance * 100).toFixed(1)}%`);
        assert.deepEqual(relay.handoffs, pools[1].handoffs, 'The 12-thread relay should make zero foreground handoffs');
        const callback = 'callback:wa_test_pool_callback';
        assert.deepEqual(nested?.handoffs, { ...relay.handoffs, [callback]: relay.handoffs[callback] + 1 },
          'The nested calls should hand off only the foreground callback');
        assert.deepEqual(residency?.handoffs, { ...nested.handoffs, [callback]: nested.handoffs[callback] + 6 },
          'Resident calls and worker-safe probes should execute without handoffs');
        assert.deepEqual(access?.handoffs, { ...residency.handoffs, 'filesystem:access': 1 },
          'Only the platform path should hand off for access');
        assert(report.logs.includes('Native worker timer handoff passed'));
        assert(speedup >= 2.5, `Expected 2.5x speedup, measured ${speedup.toFixed(2)}x`);
      }
    } catch (error) {
      failure = error;
    }
    console.log(JSON.stringify({ chrome: product, hostContention, ...report, ok: !failure, error: failure?.message,
      exceptions, pools, workerBalance, speedup, relay, nested, residency, access }, null, 2));
    if (failure) throw failure;
  } finally {
    try {
      await Promise.all([browser?.close(), server?.close()]);
    } finally {
      await rm(root, { recursive: true, force: true });
    }
  }
}
