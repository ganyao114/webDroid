import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import { createSocket } from 'node:dgram';
import { once } from 'node:events';
import { copyFile, mkdtemp, readFile, rm, writeFile } from 'node:fs/promises';
import { createServer as createHttpsServer } from 'node:https';
import { createServer } from 'node:net';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import { connect } from 'node:tls';
import { parseArgs, promisify } from 'node:util';

import { launchChrome } from '../../tools/chrome_harness/cdp_client.mjs';
import { startServer } from '../../tools/chrome_harness/serve.mjs';

const { values } = parseArgs({ options: { 'wasm-build': { type: 'string' }, chrome: { type: 'string' } } });
const wasmBuild = resolve(values['wasm-build'] ?? 'build-wasm');
const build = join(wasmBuild, 'tests/m1_dbt_elf');
const root = await mkdtemp(join(tmpdir(), 'worker-network-'));
const [cert, key] = await Promise.all(['cert', 'key'].map(name => readFile(new URL(`localhost-${name}.pem`, import.meta.url))));
const body = Buffer.alloc(1024 * 1024 + 33);
for (let i = 0; i < body.length; ++i) body[i] = i % 251;

const failed = Promise.withResolvers();
void failed.promise.catch(() => {});
const timeout = setTimeout(() => failed.reject(new Error('TLS relays did not finish in time')), 55_000);
const sessions = [];
const streams = new Set();
const udp = ['127.0.0.1', '::1'].map((host, index) => {
  const socket = createSocket(index ? 'udp6' : 'udp4');
  const clients = new Map();
  socket.on('message', (bytes, remote) => {
    const reply = () => socket.send(bytes, remote.port, remote.address, error => { if (error) failed.reject(error); });
    if (clients.size === 4) return reply();
    clients.set(remote.port, reply);
    // Keep all four guest threads waiting in the network poll at once.
    if (clients.size === 4) for (const send of clients.values()) send();
  });
  socket.on('error', failed.reject);
  return { host, socket, clients };
});

async function buildUdpFixture() {
  const cache = await readFile(join(wasmBuild, 'CMakeCache.txt'), 'utf8');
  const ndk = /^WA_ANDROID_NDK_BIN:PATH=(.+)$/m.exec(cache)?.[1];
  assert(ndk, 'The Wasm build must configure WA_ANDROID_NDK_BIN');
  const fixture = join(root, 'udp.c');
  await writeFile(fixture, `
    #include <arpa/inet.h>
    #include <errno.h>
    #include <poll.h>
    #include <stdint.h>
    #include <string.h>
    #include <sys/epoll.h>
    #include <sys/socket.h>
    #include <unistd.h>
    #define CHECK(test) do { if (!(test)) return __LINE__; } while (0)

    // This entry is selected by the native-worker network test dispatcher.
    int wa_native_worker_tls_relay(uint32_t ports) {
      for (int family = AF_INET; ; family = AF_INET6) {
        int fd = socket(family, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_UDP);
        CHECK(fd >= 0);
        struct sockaddr_in v4 = { .sin_family = AF_INET, .sin_port = htons(ports >> 16),
          .sin_addr = { htonl(INADDR_LOOPBACK) } };
        struct sockaddr_in6 v6 = { .sin6_family = AF_INET6, .sin6_port = htons(ports & 65535),
          .sin6_addr = IN6ADDR_LOOPBACK_INIT };
        const struct sockaddr* target = family == AF_INET ? (void*)&v4 : (void*)&v6;
        socklen_t length = family == AF_INET ? sizeof(v4) : sizeof(v6);
        CHECK(connect(fd, target, length) == 0);
        struct sockaddr_storage from;
        socklen_t size = sizeof(from);
        CHECK(getpeername(fd, (void*)&from, &size) == 0 && size == length);
        CHECK(memcmp(target, &from, length) == 0);
        size = sizeof(from);
        CHECK(getsockname(fd, (void*)&from, &size) == 0 && size == length);
        CHECK(((struct sockaddr_in*)&from)->sin_port != 0);

        const char bytes[] = "native pool UDP packet";
        char in[sizeof(bytes)];
        CHECK(recv(fd, in, sizeof(in), MSG_DONTWAIT) == -1 && errno == EAGAIN);
        int epoll = epoll_create1(0);
        struct epoll_event event = { .events = EPOLLIN, .data.fd = fd };
        CHECK(epoll >= 0 && epoll_ctl(epoll, EPOLL_CTL_ADD, fd, &event) == 0);
        CHECK(send(fd, bytes, sizeof(bytes), 0) == sizeof(bytes));
        CHECK(epoll_wait(epoll, &event, 1, 4000) == 1 && (event.events & EPOLLIN));
        CHECK(recv(fd, in, 1, MSG_PEEK | MSG_TRUNC) == sizeof(bytes) && in[0] == bytes[0]);
        size = sizeof(from);
        CHECK(recvfrom(fd, in, sizeof(in), 0, (void*)&from, &size) == sizeof(bytes));
        CHECK(size == length && memcmp(target, &from, length) == 0 && memcmp(bytes, in, sizeof(in)) == 0);
        CHECK(epoll_wait(epoll, &event, 1, 0) == 0);
        CHECK(close(fd) == 0 && close(epoll) == 0);
        if (family == AF_INET6) return 0;
      }
    }
  `);
  await promisify(execFile)(join(ndk, 'aarch64-linux-android24-clang'),
    ['-O2', '-fno-builtin', '-shared', '-fPIC', '-Wl,--no-undefined', '-o', join(root, 'udp.so'), fixture]);
}

const webviewHtml = '<title>Bridge fixture</title><script>globalThis.guestValue = 41</script>';
const webviewTest = `
  import { BrowserIframeWebViewProvider } from './webview_iframe.mjs';
  import { Memory, WebViewAction, WebViewStatus, encoder } from './abi.mjs';
  const memory = new Memory({ HEAPU8: new Uint8Array(128 * 1024) });
  const provider = new BrowserIframeWebViewProvider(memory, 0, 40 * 1024, document.body, {
    interfaces: ['Android.echo'], readFile: () => encoder.encode(${JSON.stringify(webviewHtml)}),
  });
  function submit(action, request, text) {
    const slot = provider.requests.reserve();
    if (slot < 0) throw new Error('WebView request ring full');
    const p = provider.requests.offset(slot), bytes = encoder.encode(text);
    for (const [index, value] of [action, 1, 1, request, bytes.length].entries())
      memory.view.setUint32(p + index * 4, value, true);
    memory.bytes.set(bytes, p + 24);
    provider.requests.publish();
    provider.pump();
  }
  async function evaluate(source, request) {
    submit(WebViewAction.EVAL, request, source);
    for (const deadline = performance.now() + 6000; performance.now() < deadline;) {
      const p = provider.events.peek();
      if (!p) { await new Promise(resolve => setTimeout(resolve, 5)); continue; }
      const status = memory.u32(p), id = memory.u32(p + 8), value = memory.utf8(p + 16, memory.u32(p + 12));
      provider.events.consume();
      if (status === WebViewStatus.INTERFACE) {
        const data = JSON.parse(value);
        if (data.method !== 'Android.echo') throw new Error('Unexpected interface method');
        submit(WebViewAction.REPLY, id, JSON.stringify(data.args[0] + 1));
      }
      if (status === WebViewStatus.ERROR) throw new Error(value);
      if (status === WebViewStatus.EVAL_RESULT && id === request) return value;
    }
    throw new Error('WebView evaluation timed out');
  }
  export async function run() {
    const results = [];
    try {
      const data = 'data:text/html,' + encodeURIComponent(${JSON.stringify(webviewHtml)});
      let id = 0;
      for (const url of ['file:///android_asset/bridge.html', data, '/webview-test.html']) {
        submit(WebViewAction.OPEN, 0, url);
        results.push(await evaluate('(globalThis.savedEcho = Android.echo)(guestValue)', ++id));
        results.push(await evaluate('({ number: guestValue, absent: undefined })', ++id));
        results.push(await evaluate('throw new Error("test")', ++id));
        provider.setInterfaces(1, []);
        results.push(await evaluate('typeof globalThis.Android', ++id));
        results.push(await evaluate('savedEcho(guestValue).then(() => false, () => true)', ++id));
      }
      const foreign = new URL('/webview-test.html', location.href);
      foreign.hostname = location.hostname === 'localhost' ? '127.0.0.1' : 'localhost';
      submit(WebViewAction.OPEN, 0, foreign.href);
      results.push(await evaluate('guestValue', ++id));
      const frame = provider.views.get(1).frame;
      results.push(frame.credentialless && frame.sandbox.contains('allow-forms') &&
        !frame.sandbox.contains('allow-same-origin'));
      return results;
    } finally { provider.dispose(); }
  }
`;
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
  for (const { host, socket } of udp) {
    socket.bind(0, host);
    await once(socket, 'listening');
  }
  const ports = https.address().port * 65536 + relay.address().port;
  const udpPorts = udp[0].socket.address().port * 65536 + udp[1].socket.address().port;
  const module = 'test_m1_dbt_elf_shared';
  await Promise.all([
    buildUdpFixture(),
    ...['mjs', 'wasm'].map(ext => copyFile(join(build, `${module}.${ext}`), join(root, `${module}.${ext}`))),
    copyFile(join(build, 'arm64-v8a/libwa_fixture.so'), join(root, 'arm64.so')),
    ...['net_bridge', 'net_bridge_protocol', 'net_bridge_worker'].map(name =>
      copyFile(new URL(`../../web/launcher/${name}.mjs`, import.meta.url), join(root, `${name}.mjs`))),
    ...['abi', 'webview_iframe'].map(name =>
      copyFile(new URL(`../../web/surfaceflinger/${name}.mjs`, import.meta.url), join(root, `${name}.mjs`))),
    writeFile(join(root, 'webview-test.html'), webviewHtml),
    writeFile(join(root, 'webview-test.mjs'), webviewTest),
    writeFile(join(root, 'index.html'), `<script type="module">
      globalThis.runNetwork = protocol => new Promise(resolve => {
        const worker = new Worker('./test.mjs', { type: 'module' });
        worker.onmessage = ({ data }) => { worker.terminate(); resolve(data); };
        worker.onerror = event => { worker.terminate(); resolve({ error: event.message }); };
        worker.postMessage(protocol);
      });
      globalThis.runNetwork('tcp').then(result => globalThis.result = result);
    </script>`),
    writeFile(join(root, 'test.mjs'), `
      import createModule from './${module}.mjs';
      import { createNetBridge } from './net_bridge.mjs';
      const logs = [];
      let bridge;
      self.onmessage = async ({ data }) => { try {
        const module = await createModule({ noInitialRun: true, waDbtNativeWorkerCount: 4,
          print: line => logs.push(line), printErr: line => logs.push(line) });
        module.waNetBridge = bridge = createNetBridge();
        if (!await bridge.ready(5000)) throw new Error('Network worker did not connect');
        const fixture = await fetch(data === 'udp' ? './udp.so' : './arm64.so');
        module.FS.writeFile('/arm64.so', new Uint8Array(await fixture.arrayBuffer()));
        const status = module.callMain(['--native-network', '/arm64.so', data === 'udp' ? '${udpPorts}' : '${ports}']);
        bridge.close();
        postMessage({ status, logs });
      } catch (error) {
        postMessage({ error: String(error), logs });
      } finally {
        bridge?.close();
      } };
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
  const { result: { value: udpResult }, exceptionDetails } = await cdp.send('Runtime.evaluate', {
    expression: "runNetwork('udp')", awaitPromise: true, returnByValue: true,
  }, sessionId, 45_000);
  assert(!exceptionDetails, exceptionDetails?.exception?.description);
  assert.equal(udpResult?.status, 0, JSON.stringify(udpResult));
  const datagrams = JSON.parse(udpResult.logs.find(line => line.startsWith('network ')).slice('network '.length));
  assert.deepEqual(datagrams.handoffs, {});
  assert.deepEqual(datagrams.foregroundThreads, {});
  assert.equal(datagrams.workers.length, 4);
  assert(datagrams.workers.every(worker => worker.instructions > 0));
  assert(udp.every(({ clients }) => clients.size === 4));
  const webview = await cdp.send('Runtime.evaluate', {
    expression: "import('./webview-test.mjs').then(test => test.run())", awaitPromise: true, returnByValue: true,
  }, sessionId, 30_000);
  assert(!webview.exceptionDetails, webview.exceptionDetails?.exception?.description);
  const pageResults = ['42', '{"number":41}', 'null', '"undefined"', 'true'];
  assert.deepEqual(webview.result.value, [...pageResults, ...pageResults, ...pageResults, 'null', true]);
  console.log(JSON.stringify({ chrome: product, tlsSessions: sessions.length,
    receivedBytes: delivered.reduce((sum, bytes) => sum + bytes, 0), ...telemetry, udp: datagrams, webview: 'passed' }));
} finally {
  clearTimeout(timeout);
  for (const { socket } of udp) {
    try { socket.close(); }
    catch (error) { if (error.code !== 'ERR_SOCKET_DGRAM_NOT_RUNNING') throw error; }
  }
  for (const socket of streams) socket.destroy();
  await Promise.all([browser?.close(), server?.close(), ...[relay, https].filter(listener => listener.listening)
    .map(listener => new Promise(done => listener.close(done)))]);
  await rm(root, { recursive: true, force: true });
}
