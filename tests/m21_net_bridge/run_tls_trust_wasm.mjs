import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import { resolve } from 'node:path';
import { createServer } from 'node:tls';
import { pathToFileURL } from 'node:url';
import { isMainThread, parentPort, Worker, workerData } from 'node:worker_threads';

import { startServer } from '../../tools/chrome_harness/serve.mjs';
import { createNetBridge } from '../../web/launcher/net_bridge.mjs';
import { runNetworkWorker } from '../../web/launcher/net_bridge_worker.mjs';

const certFile = new URL('./localhost-cert.pem', import.meta.url);
const keyFile = new URL('./localhost-key.pem', import.meta.url);

async function verify({ wasm, framework, fallback, origin, port }) {
  const { default: createModule } = await import(pathToFileURL(wasm).href);
  const module = await createModule();
  const network = new Worker(new URL(import.meta.url), { workerData: { network: true } });
  const bridge = module.waNetBridge = createNetBridge({ url: `${origin}/ws-net`, worker: network });
  try {
    assert(await bridge.ready(), 'Wasm TLS network worker did not connect');
    for (const [path, source] of [['/framework.jar', framework], ['/fallback.dex', fallback], ['/localhost.pem', certFile]]) {
      module.FS.writeFile(path, await readFile(source));
    }
    assert.equal(module.callMain([String(port)]), 0);
  } finally {
    bridge.close();
  }
}

if (workerData?.network) {
  parentPort.once('message', message => { void runNetworkWorker(message); });
} else if (!isMainThread) {
  await verify(workerData);
  parentPort.postMessage('verified');
} else {
  const [wasm, framework, fallback] = process.argv.slice(2).map(path => resolve(path));
  let worker, proxy, negotiated;
  const sockets = new Set();
  const peer = createServer({ cert: await readFile(certFile), key: await readFile(keyFile), minVersion: 'TLSv1.3' }, socket => {
    negotiated = socket.getProtocol();
    socket.once('data', bytes => {
      if (bytes.toString() === 'Q') socket.end('A');
      else socket.destroy();
    });
    socket.on('error', () => {});
  });
  peer.on('connection', socket => {
    sockets.add(socket);
    socket.once('close', () => sockets.delete(socket));
  });
  try {
    await new Promise((done, fail) => {
      peer.once('error', fail);
      peer.listen(0, '127.0.0.1', done);
    });
    proxy = await startServer();
    worker = new Worker(new URL(import.meta.url), {
      workerData: { wasm, framework, fallback, origin: proxy.origin, port: peer.address().port },
    });
    const result = await new Promise((done, fail) => {
      worker.once('message', done);
      worker.once('error', fail);
      worker.once('exit', code => fail(new Error(`Wasm JSSE fixture exited (${code})`)));
    });
    assert.equal(result, 'verified');
    assert.equal(negotiated, 'TLSv1.3');
  } finally {
    await worker?.terminate();
    for (const socket of sockets) socket.destroy();
    await proxy?.close();
    await new Promise(done => peer.close(done));
  }
}
