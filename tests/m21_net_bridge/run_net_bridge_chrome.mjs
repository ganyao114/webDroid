import assert from 'node:assert/strict';
import { once } from 'node:events';
import { copyFile, mkdtemp, readFile, rm, writeFile } from 'node:fs/promises';
import { createServer as createHttpsServer } from 'node:https';
import { createServer } from 'node:net';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import { connect } from 'node:tls';
import { parseArgs } from 'node:util';

import { launchChrome } from '../../tools/chrome_harness/cdp_client.mjs';
import { startServer } from '../../tools/chrome_harness/serve.mjs';

const { values } = parseArgs({ options: { 'wasm-build': { type: 'string' }, chrome: { type: 'string' } } });
const build = resolve(values['wasm-build'] ?? 'build-wasm', 'tests/m1_dbt_elf');
const root = await mkdtemp(join(tmpdir(), 'worker-network-'));
const [cert, key] = await Promise.all(['cert', 'key'].map(name => readFile(new URL(`localhost-${name}.pem`, import.meta.url))));
const body = Buffer.alloc(1024 * 1024 + 33);
for (let i = 0; i < body.length; ++i) body[i] = i % 251;

const failed = Promise.withResolvers();
void failed.promise.catch(() => {});
const timeout = setTimeout(() => failed.reject(new Error('TLS relays did not finish in time')), 55_000);
const sessions = [];
const streams = new Set();
const https = createHttpsServer({ cert, key, minVersion: 'TLSv1.3' }, (req, res) => {
  if (req.url !== '/relay') {
    res.writeHead(404).end();
    return;
  }
  res.writeHead(200, { 'Content-Length': body.length, Connection: 'close' }).end(body);
});
const relay = createServer(socket => {
  if (sessions.length >= 4) {
    failed.reject(new Error('Unexpected extra TLS relay'));
    socket.destroy();
    return;
  }
  const done = Promise.withResolvers();
  sessions.push(done.promise);
  const client = connect({ socket, ca: cert, servername: 'localhost', minVersion: 'TLSv1.3' }, () => {
    client.write('GET /relay HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n');
  });
  const response = [];
  client.on('data', chunk => response.push(chunk));
  client.on('error', failed.reject);
  client.on('end', () => {
    try {
      assert.equal(client.authorized, true);
      assert.equal(client.getProtocol(), 'TLSv1.3');
      const bytes = Buffer.concat(response);
      const header = bytes.indexOf('\r\n\r\n');
      assert.match(bytes.subarray(0, header).toString(), /^HTTP\/1\.1 200 OK/);
      assert(bytes.subarray(header + 4).equals(body), 'TLS payload changed during the guest relay');
      done.resolve(body.length);
    } catch (error) {
      failed.reject(error);
    }
  });
});
for (const server of [https, relay]) {
  server.on('connection', socket => {
    streams.add(socket);
    socket.once('close', () => streams.delete(socket));
  });
}

let server, browser;
try {
  for (const listener of [https, relay]) {
    listener.listen(0, '127.0.0.1');
    await once(listener, 'listening');
  }
  const ports = https.address().port * 65536 + relay.address().port;
  const module = 'test_m1_dbt_elf_shared';
  await Promise.all([
    ...['mjs', 'wasm'].map(ext => copyFile(join(build, `${module}.${ext}`), join(root, `${module}.${ext}`))),
    copyFile(join(build, 'arm64-v8a/libwa_fixture.so'), join(root, 'arm64.so')),
    ...['net_bridge', 'net_bridge_protocol', 'net_bridge_worker'].map(name =>
      copyFile(new URL(`../../web/launcher/${name}.mjs`, import.meta.url), join(root, `${name}.mjs`))),
    writeFile(join(root, 'index.html'), `<script type="module">
      const worker = new Worker('./test.mjs', { type: 'module' });
      worker.onmessage = ({ data }) => globalThis.result = data;
      worker.onerror = event => globalThis.result = { error: event.message };
    </script>`),
    writeFile(join(root, 'test.mjs'), `
      import createModule from './${module}.mjs';
      import { createNetBridge } from './net_bridge.mjs';
      const logs = [];
      let bridge;
      try {
        const module = await createModule({ noInitialRun: true, waDbtNativeWorkerCount: 4,
          print: line => logs.push(line), printErr: line => logs.push(line) });
        module.waNetBridge = bridge = createNetBridge();
        if (!await bridge.ready(5000)) throw new Error('Network worker did not connect');
        const fixture = await fetch('./arm64.so');
        module.FS.writeFile('/arm64.so', new Uint8Array(await fixture.arrayBuffer()));
        const status = module.callMain(['--native-network', '/arm64.so', '${ports}']);
        postMessage({ status, logs });
      } catch (error) {
        postMessage({ error: String(error), logs });
      } finally {
        bridge?.close();
      }
    `),
  ]);
  server = await startServer({ root });
  browser = await launchChrome({ buildDir: root, chromePath: values.chrome });
  const { cdp } = browser;
  const { product } = await cdp.send('Browser.getVersion');
  const { targetId } = await cdp.send('Target.createTarget', { url: 'about:blank' });
  const { sessionId } = await cdp.send('Target.attachToTarget', { targetId, flatten: true });
  await cdp.send('Page.navigate', { url: server.origin }, sessionId);
  const result = await Promise.race([cdp.waitFor(sessionId, 'globalThis.result', 50_000), failed.promise]);
  assert.equal(result.status, 0, JSON.stringify(result));
  assert.equal(sessions.length, 4);
  const delivered = await Promise.race([Promise.all(sessions), failed.promise]);
  const telemetry = JSON.parse(result.logs.find(line => line.startsWith('network ')).slice('network '.length));
  assert.deepEqual(telemetry.handoffs, {});
  assert.deepEqual(telemetry.foregroundThreads, {});
  assert.equal(telemetry.workers.length, 4);
  assert(telemetry.workers.every(worker => worker.instructions > 0));
  console.log(JSON.stringify({ chrome: product, tlsSessions: sessions.length,
    receivedBytes: delivered.reduce((sum, bytes) => sum + bytes, 0), ...telemetry }));
} finally {
  clearTimeout(timeout);
  for (const socket of streams) socket.destroy();
  await Promise.all([browser?.close(), server?.close(), ...[relay, https].filter(listener => listener.listening)
    .map(listener => new Promise(done => listener.close(done)))]);
  await rm(root, { recursive: true, force: true });
}
