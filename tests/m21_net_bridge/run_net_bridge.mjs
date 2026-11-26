import assert from 'node:assert/strict';
import { createHash, X509Certificate } from 'node:crypto';
import { access, copyFile, mkdir, mkdtemp, readFile, rm } from 'node:fs/promises';
import { createServer as createHttpServer } from 'node:http';
import { createServer as createHttpsServer } from 'node:https';
import { createServer as createTcpServer } from 'node:net';
import { basename, dirname, join, resolve } from 'node:path';
import { Duplex } from 'node:stream';
import { connect as tlsConnect } from 'node:tls';
import { fileURLToPath, pathToFileURL } from 'node:url';
import { isMainThread, parentPort, Worker, workerData } from 'node:worker_threads';

import { DEFAULT_CHROME, launchChrome } from '../../tools/chrome_harness/cdp_client.mjs';
import { startServer } from '../../tools/chrome_harness/serve.mjs';
import { createNetBridge } from '../../web/launcher/net_bridge.mjs';
import { runNetworkWorker } from '../../web/launcher/net_bridge_worker.mjs';
import { loadGuest, openGuestStream, runDnsGuest, runHttpGuest } from './net_guest.mjs';

const content = Buffer.alloc(512 * 1024 + 33);
for (let i = 0; i < content.length; ++i) content[i] = i & 0xff;

const certFile = new URL('./localhost-cert.pem', import.meta.url);
const keyFile = new URL('./localhost-key.pem', import.meta.url);
const tlsBody = 'wasm-guest-tls';

function listen(server) {
  return new Promise((ok, fail) => {
    server.once('error', fail);
    server.listen(0, '127.0.0.1', () => {
      server.removeListener('error', fail);
      ok(server.address().port);
    });
  });
}

const close = server => new Promise(done => server.close(done));

function tlsOverGuest(module, port, ca) {
  const stream = openGuestStream(module, port);
  const start = performance.now();
  let written = 0, read = 0;
  const socket = new Duplex({
    read() {
      void stream.read().then(bytes => {
        read += bytes?.length ?? 0;
        this.push(bytes);
      }, error => this.destroy(error));
    },
    write(bytes, _, done) {
      void stream.write(bytes).then(() => {
        written += bytes.length;
        done();
      }, done);
    },
    destroy(error, done) {
      try { stream.close(); }
      catch (cause) { error ??= cause; }
      done(error);
    },
  });
  return new Promise((ok, fail) => {
    const client = tlsConnect({ socket, ca, servername: 'localhost', minVersion: 'TLSv1.3' }, () => {
      client.write('GET /tls HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n');
    });
    const timer = setTimeout(() => client.destroy(new Error('Guest TLS exchange timed out')), 10_000);
    const response = [];
    client.on('data', bytes => response.push(bytes));
    client.once('error', fail);
    client.once('close', () => clearTimeout(timer));
    client.once('end', () => {
      try {
        assert.equal(client.authorized, true);
        const text = Buffer.concat(response).toString();
        assert.match(text, /^HTTP\/1\.1 200 OK\r\n/);
        assert(text.endsWith(`\r\n\r\n${tlsBody}`));
        assert(read > text.length && written > 256);
        ok({ protocol: client.getProtocol(), tlsMs: performance.now() - start,
          encryptedSentBytes: written, encryptedReceivedBytes: read });
      } catch (error) {
        fail(error);
      } finally {
        client.destroy();
        socket.destroy();
      }
    });
  });
}

async function nodeGuest({ runtime, elf, origin, tlsPort, dnsHost, ...ports }) {
  const { default: createModule } = await import(pathToFileURL(runtime).href);
  const module = await createModule();
  const worker = new Worker(new URL(import.meta.url), { workerData: { networkWorker: true } });
  const bridge = module.waNetBridge = createNetBridge({ url: `${origin}/ws-net`, worker });
  let release;
  try {
    assert(await bridge.ready(), 'Node network worker did not connect');
    release = loadGuest(module, await readFile(elf));
    const httpMs = runHttpGuest(module, ports);
    return { httpMs, ...runDnsGuest(module, dnsHost), ...await tlsOverGuest(module, tlsPort, await readFile(certFile)) };
  } finally {
    release?.();
    bridge.close();
  }
}

async function evaluate(cdp, sessionId, expression, timeout) {
  const { result, exceptionDetails } = await cdp.send('Runtime.evaluate', {
    expression, awaitPromise: true, returnByValue: true,
  }, sessionId, timeout);
  assert(!exceptionDetails, exceptionDetails?.exception?.description ?? exceptionDetails?.text);
  return result.value;
}

async function chromeTls(cdp, sessionId, ports) {
  let socket, encryptedSentBytes = 0, encryptedReceivedBytes = 0;
  const failed = Promise.withResolvers();
  const binding = 'waM21Tls';
  // Chrome's HTTPS client connects here. Relay its ciphertext through the
  // browser worker's ARM64 guest socket to the actual TLS server.
  const relay = createTcpServer({ allowHalfOpen: true }, peer => {
    if (socket) { peer.destroy(); return; }
    socket = peer;
    peer.on('error', failed.reject);
    peer.on('data', bytes => {
      encryptedSentBytes += bytes.length;
      peer.pause();
      const encoded = JSON.stringify(bytes.toString('base64'));
      void evaluate(cdp, sessionId, `waM21NetWorker.postMessage(Uint8Array.fromBase64(${encoded}))`)
        .then(() => peer.resume(), failed.reject);
    });
  });
  function receive({ name, payload }, sender) {
    if (name !== binding || sender !== sessionId) return;
    if (payload.startsWith('!')) { failed.reject(new Error(payload.slice(1))); return; }
    if (!socket) { failed.reject(new Error('Received guest data before the TLS client connected')); return; }
    if (!payload) { socket.end(); return; }
    const bytes = Buffer.from(payload, 'base64');
    encryptedReceivedBytes += bytes.length;
    socket.write(bytes);
  }
  try {
    const port = await listen(relay);
    await cdp.send('Runtime.enable', {}, sessionId);
    await cdp.send('Runtime.addBinding', { name: binding }, sessionId);
    cdp.on('Runtime.bindingCalled', receive);
    const { status, body, ...report } = await Promise.race([
      failed.promise,
      evaluate(cdp, sessionId, `(async () => {
        const worker = globalThis.waM21NetWorker = new Worker('./net_browser_worker.mjs', { type: 'module' });
        const report = await new Promise(ready => {
          worker.onmessage = ({ data }) => {
            if (data instanceof Uint8Array) waM21Tls(data.toBase64());
            else if (data.error) waM21Tls('!' + data.error);
            else if (data.eof) waM21Tls('');
            else ready(data);
          };
          worker.onerror = error => waM21Tls('!' + error.message);
          worker.postMessage(${JSON.stringify(ports)});
        });
        const start = performance.now();
        const response = await fetch('https://localhost:${port}/tls');
        const body = await response.text();
        return { ...report, tlsMs: performance.now() - start, webgpu: !!navigator.gpu, status: response.status, body };
      })()`, 45_000),
    ]);
    assert.equal(status, 200);
    assert.equal(body, tlsBody);
    assert(encryptedReceivedBytes > body.length && encryptedSentBytes > 256);
    return { ...report, encryptedSentBytes, encryptedReceivedBytes };
  } finally {
    cdp.off('Runtime.bindingCalled', receive);
    socket?.destroy();
    await close(relay);
  }
}

async function chromeGuest(root, { runtime, elf, ...ports }, cert) {
  const fixtureDir = join(root, 'tests/m21_net_bridge');
  const launcherDir = join(root, 'web/launcher');
  const buildDir = join(root, 'build');
  await Promise.all([fixtureDir, launcherDir, buildDir].map(path => mkdir(path, { recursive: true })));
  await Promise.all([
    ...['net_test.html', 'net_browser_worker.mjs', 'net_guest.mjs'].map(name =>
      copyFile(new URL(name, import.meta.url), join(fixtureDir, name))),
    ...['net_bridge_protocol.mjs', 'net_bridge.mjs', 'net_bridge_worker.mjs'].map(name =>
      copyFile(new URL(`../../web/launcher/${name}`, import.meta.url), join(launcherDir, name))),
    ...[runtime, runtime.replace(/\.mjs$/, '.wasm'), elf].map(file => copyFile(file, join(buildDir, basename(file)))),
  ]);
  const server = await startServer({ root });
  let browser;
  try {
    const spki = new X509Certificate(cert).publicKey.export({ type: 'spki', format: 'der' });
    const pin = createHash('sha256').update(spki).digest('base64');
    browser = await launchChrome({ buildDir: root, extraFlags: [`--ignore-certificate-errors-spki-list=${pin}`] });
    const { cdp } = browser;
    const { product } = await cdp.send('Browser.getVersion');
    const { targetId } = await cdp.send('Target.createTarget', { url: 'about:blank' });
    const { sessionId } = await cdp.send('Target.attachToTarget', { targetId, flatten: true });
    await cdp.send('Page.navigate', { url: `${server.origin}/tests/m21_net_bridge/net_test.html` }, sessionId);
    await cdp.waitFor(sessionId, 'document.readyState === "complete" && crossOriginIsolated', 10_000);
    return { browser: product, ...await chromeTls(cdp, sessionId, ports) };
  } finally {
    await browser?.close();
    await server.close();
  }
}

async function run() {
  const [engine, runtimePath, elfPath] = process.argv.slice(2);
  const runtime = resolve(runtimePath), elf = resolve(elfPath);
  let server, https, root, worker;
  const tlsPeers = new Set();
  if (engine === 'chrome' && !await access(DEFAULT_CHROME).then(() => true, () => false)) {
    console.log('Chrome is absent');
    return;
  }
  const http = createHttpServer((request, response) => {
    assert.equal(request.url, '/media');
    response.writeHead(200, { 'Content-Length': content.length, Connection: 'close' });
    response.end(content);
  });
  try {
    const httpPort = await listen(http);
    const unused = createTcpServer();
    const unusedPort = await listen(unused);
    await close(unused);
    const cert = await readFile(certFile);
    let protocol;
    https = createHttpsServer({ cert, key: await readFile(keyFile), minVersion: 'TLSv1.3' }, (request, response) => {
      assert.equal(request.url, '/tls');
      protocol = request.socket.getProtocol();
      response.writeHead(200, {
        'Content-Length': tlsBody.length, Connection: 'close', 'Access-Control-Allow-Origin': '*',
      });
      response.end(tlsBody);
    });
    https.on('connection', socket => {
      tlsPeers.add(socket);
      socket.once('close', () => tlsPeers.delete(socket));
    });
    const tlsPort = await listen(https);
    // The HTTP fixture always resolves localhost. An optional second lookup exercises the host resolver with a DNS name.
    const args = { runtime, elf, httpPort, unusedPort, tlsPort, dnsHost: process.env.WA_M21_DNS_HOST };
    if (engine === 'chrome') {
      root = await mkdtemp(join(dirname(runtime), 'chrome-network-'));
      const report = await chromeGuest(root, args, cert);
      assert.equal(protocol, 'TLSv1.3');
      console.log(JSON.stringify({ ...report, protocol }));
    } else {
      server = await startServer();
      worker = new Worker(new URL(import.meta.url), { workerData: { ...args, origin: server.origin } });
      const report = await new Promise((ok, fail) => {
        worker.once('message', ok);
        worker.once('error', fail);
        worker.once('exit', code => fail(new Error(`Wasm fixture worker exited (${code})`)));
      });
      console.log(JSON.stringify(report));
    }
  } finally {
    await worker?.terminate();
    await server?.close();
    http.closeAllConnections();
    await close(http);
    if (https) {
      for (const socket of tlsPeers) socket.destroy();
      await close(https);
    }
    if (root) await rm(root, { recursive: true, force: true });
  }
}

if (isMainThread) await run();
else if (workerData.networkWorker) parentPort.once('message', runNetworkWorker);
else parentPort.postMessage(await nodeGuest(workerData));
