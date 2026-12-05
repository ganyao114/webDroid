import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import { once } from 'node:events';
import { mkdir, mkdtemp, rm, writeFile } from 'node:fs/promises';
import { createServer as createHttpServer, request } from 'node:http';
import { createServer } from 'node:net';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { test } from 'node:test';

import { startServer } from '../../tools/chrome_harness/serve.mjs';
import { createNetBridge } from '../../web/launcher/net_bridge.mjs';
import { BridgeState, Errno, FrameRing, Net, Signal, closeNetworkTransport, endpointBody, frameOverhead, guestIdBit,
  maxFrameBytes, netFrame, readEndpoints, readFrame, readUint, signalCount, targetBody, uintBody, wake,
  wireText } from '../../web/launcher/net_bridge_protocol.mjs';
import { runNetworkWorker } from '../../web/launcher/net_bridge_worker.mjs';

test('the staged shell is the default page when the root has no index', async () => {
  const root = await mkdtemp(join(tmpdir(), 'wa-browser-root-'));
  const shell = join(root, 'web/shell');
  let server;
  try {
    server = await startServer({ root });
    assert.equal((await fetch(server.origin)).status, 404);
    await mkdir(shell, { recursive: true });
    await writeFile(join(shell, 'index.html'), '<h1>Shell</h1>');
    const redirect = await fetch(server.origin, { redirect: 'manual' });
    assert.equal(redirect.status, 302);
    assert.equal(redirect.headers.get('location'), '/web/shell/');
    assert.equal(await (await fetch(server.origin)).text(), '<h1>Shell</h1>');
    await writeFile(join(root, 'index.html'), '<h1>Root</h1>');
    const index = await fetch(server.origin, { redirect: 'manual' });
    assert.equal(index.status, 200);
    assert.equal(await index.text(), '<h1>Root</h1>');
  } finally {
    await server?.close();
    await rm(root, { recursive: true, force: true });
  }
});

test('shared frames wrap over the end of the ring and survive index overflow', () => {
  const ring = new FrameRing(FrameRing.allocate(128 * 1024));
  Atomics.store(ring.indices, 0, -3);
  Atomics.store(ring.indices, 1, -3);
  const first = netFrame(Net.DATA, 1, new Uint8Array(maxFrameBytes - 5).fill(0x3a));
  const second = netFrame(Net.DNS_RESULT, 2, new Uint8Array(67).fill(0x82));
  assert(ring.write(first));
  assert(!ring.write(first));
  assert(ring.write(second));
  assert.deepEqual(ring.read(), first);
  assert.deepEqual(ring.read(), second);
  assert.equal(ring.read(), undefined);
});

test('reading a failed stream after SO_ERROR still reports the transport error', () => {
  const worker = { postMessage() {}, terminate() {} };
  const bridge = createNetBridge({ url: 'ws://localhost/ws-net', worker });
  try {
    Atomics.store(bridge.signals, Signal.STATE, BridgeState.OPEN);
    const stream = {};
    assert.equal(bridge.attach(stream, 2, {}), 0);
    const socket = stream.waNetSocket;
    assert.equal(socket.connect(2, '127.0.0.1', 443), -Errno.EINPROGRESS);
    assert(bridge.incoming.write(netFrame(Net.ERROR, socket.id, uintBody(Errno.ECONNRESET))));
    assert.deepEqual(socket.option(1, 4), [Errno.ECONNRESET]);
    assert.deepEqual(socket.option(1, 4), [0]);
    assert.equal(socket.receive(new Uint8Array(1), 0, true), -Errno.ECONNRESET);
  } finally {
    bridge.close();
  }
});

test('partial TLS record reads return byte credit and peeks leave the window unchanged', () => {
  const worker = { postMessage() {}, terminate() {} };
  const bridge = createNetBridge({ url: 'ws://localhost/ws-net', worker });
  try {
    Atomics.store(bridge.signals, Signal.STATE, BridgeState.OPEN);
    const stream = {};
    assert.equal(bridge.attach(stream, 2, {}), 0);
    const socket = stream.waNetSocket;
    const peer = { address: '127.0.0.1', port: 443 };
    assert.equal(socket.connect(2, peer.address, peer.port), -Errno.EINPROGRESS);
    assert.equal(readFrame(bridge.outgoing.read()).type, Net.TCP_CONNECT);
    assert(bridge.incoming.write(netFrame(Net.CONNECTED, socket.id,
      endpointBody({ address: '127.0.0.1', port: 51000 }, peer))));
    const record = Uint8Array.of(22, 3, 3, 0, 4, 14, 0, 0, 0);
    assert(bridge.incoming.write(netFrame(Net.DATA, socket.id, record)));
    const header = new Uint8Array(5);
    assert.equal(socket.receive(header, 2, true), header.length);
    assert.equal(bridge.outgoing.read(), undefined);

    assert.equal(socket.receive(header, 0, true), header.length);
    assert.deepEqual(header, record.subarray(0, header.length));
    const first = readFrame(bridge.outgoing.read());
    assert.equal(first.type, Net.TCP_CREDIT);
    assert.equal(first.id, socket.id);
    assert.equal(readUint(first.body), header.length);

    const body = new Uint8Array(4);
    assert.equal(socket.receive(body, 0, true), body.length);
    assert.deepEqual(body, record.subarray(header.length));
    const last = readFrame(bridge.outgoing.read());
    assert.equal(last.type, Net.TCP_CREDIT);
    assert.equal(last.id, socket.id);
    assert.equal(readUint(last.body), body.length + frameOverhead);
  } finally {
    bridge.close();
  }
});

test('a browser network wait also wakes for a foreground handoff', async () => {
  const bridge = createNetBridge({ url: 'ws://localhost/ws-net', worker: { postMessage() {}, terminate() {} } });
  const foreground = new Int32Array(new SharedArrayBuffer(8));
  const index = 1;
  try {
    const net = bridge.clientSignal();
    const handoff = Atomics.load(foreground, index);
    const wait = bridge.waitForClientSignalAsync(net, 1000, foreground, index, handoff);
    Atomics.add(foreground, index, 1);
    assert.equal(Atomics.notify(foreground, index), 1);
    assert.equal(await wait, 'ok');
    assert.equal(bridge.clientSignal(), net);
    assert.equal(bridge.waitForClientSignalAsync(net, 1000, foreground, index, handoff), 'not-equal');

    const currentHandoff = Atomics.load(foreground, index);
    const nextWait = bridge.waitForClientSignalAsync(net, 1000, foreground, index, currentHandoff);
    Atomics.add(bridge.signals, Signal.CLIENT, 1);
    assert(Atomics.notify(bridge.signals, Signal.CLIENT) > 0);
    assert.equal(await nextWait, 'ok');
    assert.equal(Atomics.load(foreground, index), currentHandoff);
    assert.equal(bridge.waitForClientSignalAsync(net, 1000, foreground, index, currentHandoff), 'not-equal');
    assert.equal(bridge.waitForClientSignalAsync(bridge.clientSignal(), 0, foreground, index, currentHandoff),
      'timed-out');
  } finally {
    bridge.close();
  }
});

test('a proxy can connect after a caller stops waiting for startup', async () => {
  const server = await startServer();
  let options, running;
  const bridge = createNetBridge({
    url: `${server.origin}/ws-net`,
    worker: { postMessage(data) { options = data; }, terminate() {} },
  });
  try {
    assert.equal(await bridge.ready(0), false);
    assert.equal(Atomics.load(bridge.signals, Signal.STATE), BridgeState.STARTING);
    const ready = bridge.ready();
    await new Promise(resolve => setTimeout(resolve, 3100));
    running = runNetworkWorker(options, null);
    assert.equal(await ready, true);
    assert.equal(bridge.connected, true);
  } finally {
    bridge.close();
    await running;
    await server.close();
  }
});

test('guest rings in Wasm memory deliver events directly while the pool is active', { timeout: 5000 }, async () => {
  const server = await startServer();
  const port = new EventTarget();
  let running;
  const bridge = createNetBridge({ url: new URL('/ws-net', server.origin), worker: {
    postMessage(data) {
      if (data.url) running = runNetworkWorker(data, port);
      else port.dispatchEvent(new MessageEvent('message', { data }));
    },
    terminate() {},
  } });
  try {
    assert(await bridge.ready(4000));
    const memory = new WebAssembly.Memory({ initial: 5, maximum: 6, shared: true });
    const capacity = 128 * 1024;
    const work = 0, client = 4, state = 8, commands = 64, events = commands + 8 + capacity;
    bridge.bindGuestTransport({ memory, work, client, state, commands, events, capacity });
    bridge.setGuestPoolActive(1, true);
    memory.grow(1);
    const workSignal = new Int32Array(memory.buffer, work, 1);
    const clientSignal = new Int32Array(memory.buffer, client, 1);
    const outgoing = new FrameRing(memory.buffer, commands, capacity);
    const incoming = new FrameRing(memory.buffer, events, capacity);

    const foreground = Atomics.load(bridge.signals, Signal.FOREGROUND);
    assert(outgoing.write(netFrame(Net.DNS_RESOLVE, guestIdBit, targetBody('localhost', 0, 4))));
    wake(workSignal, 0);
    let reply;
    const until = performance.now() + 4000;
    while (performance.now() < until) {
      const observed = Atomics.load(clientSignal, 0);
      reply = incoming.read();
      if (reply) break;
      await Atomics.waitAsync(clientSignal, 0, observed, until - performance.now()).value;
    }
    assert(reply, 'The DNS reply should wake a Wasm waiter');
    const { type, id, body } = readFrame(reply);
    assert.equal(type, Net.DNS_RESULT);
    assert.equal(id, guestIdBit);
    assert.equal(wireText(body), '127.0.0.1');
    assert.equal(Atomics.load(bridge.signals, Signal.FOREGROUND), foreground);
    assert.equal(bridge.incoming.read(), undefined);
  } finally {
    bridge.close();
    await running;
    await server.close();
  }
});

test('WebSocket close publishes queued data after the event ring drains', { timeout: 5000 }, async t => {
  const payload = new Uint8Array(maxFrameBytes - 5).fill(0xa5);
  const data = netFrame(Net.DATA, 1, payload);
  const frame = Buffer.alloc(10 + data.length);
  frame[0] = 0x82;
  frame[1] = 127;
  frame.writeBigUInt64BE(BigInt(data.length), 2);
  frame.set(data, 10);
  const closing = Buffer.from([0x88, 2, 0x03, 0xe8]);
  const server = createHttpServer();
  let peer;
  server.on('upgrade', ({ headers }, socket) => {
    peer = socket;
    socket.resume();
    const accept = createHash('sha1')
      .update(headers['sec-websocket-key'] + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11').digest('base64');
    socket.write('HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n' +
      `Sec-WebSocket-Accept: ${accept}\r\n\r\n`);
    socket.end(Buffer.concat([frame, frame, closing]));
  });
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');

  const closed = Promise.withResolvers();
  const Socket = globalThis.WebSocket;
  globalThis.WebSocket = class extends Socket {
    constructor(url) {
      super(url);
      this.addEventListener('close', closed.resolve, { once: true });
    }
  };
  t.after(() => { globalThis.WebSocket = Socket; });
  const signals = new Int32Array(new SharedArrayBuffer(signalCount * Int32Array.BYTES_PER_ELEMENT));
  const events = FrameRing.allocate(128 * 1024);
  const incoming = new FrameRing(events);
  const worker = runNetworkWorker({
    url: `ws://127.0.0.1:${server.address().port}/ws-net`,
    control: signals.buffer, commands: FrameRing.allocate(), events,
  }, null);
  try {
    await closed.promise;
    assert.equal(Atomics.load(signals, Signal.STATE), BridgeState.OPEN);
    assert.deepEqual(incoming.read(), data);
    wake(signals, Signal.WORKER);
    await worker;
    assert.deepEqual(incoming.read(), data);
    assert.equal(incoming.read(), undefined);
    assert.equal(Atomics.load(signals, Signal.STATE), BridgeState.CLOSED);
  } finally {
    closeNetworkTransport(signals);
    await worker;
    peer?.destroy();
    await new Promise(done => server.close(done));
  }
});

function upgrade(origin, headers = {}) {
  return new Promise((done, fail) => {
    const client = request(`${origin}/ws-net`, { headers: {
      Connection: 'Upgrade', Upgrade: 'websocket', 'Sec-WebSocket-Version': '13',
      'Sec-WebSocket-Key': 'dGhlIHNhbXBsZSBub25jZQ==', ...headers,
    } });
    client.once('upgrade', (response, socket) => done({ response, socket }));
    client.once('response', response => { response.resume(); done({ response }); });
    client.once('error', fail);
    client.end();
  });
}

test('loopback WebSocket rejects foreign origins and invalid frames', async () => {
  const proxy = await startServer();
  try {
    const denied = await upgrade(proxy.origin, { Origin: 'https://example.invalid' });
    assert.equal(denied.response.statusCode, 403);
    const deniedHost = await upgrade(proxy.origin, { Host: 'example.invalid' });
    assert.equal(deniedHost.response.statusCode, 403);
    const oversized = Buffer.from([0x82, 0xff, 0, 0, 0, 0, 1, 0, 0, 0]);
    for (const frame of [Buffer.from([0x82, 0]), oversized]) {
      const { response, socket } = await upgrade(proxy.origin, { Origin: proxy.origin });
      assert.equal(response.statusCode, 101);
      assert.equal(response.headers['sec-websocket-accept'], 's3pPLMBiTxaQ9kYGzzhZRbK+xOo=');
      try {
        socket.write(frame);
        const [reply] = await once(socket, 'data');
        assert.deepEqual(reply.subarray(0, 4), Buffer.from([0x88, 2, 3, 0xea]));
      } finally {
        socket.destroy();
      }
    }
  } finally {
    await proxy.close();
  }
});

test('binary proxy resolves DNS, forwards half-close and reclaims TCP sockets', async () => {
  const proxy = await startServer();
  const peers = new Set();
  const tcp = createServer({ allowHalfOpen: true }, socket => {
    peers.add(socket);
    socket.on('data', data => socket.write(data));
    socket.on('end', () => socket.end('fin'));
    socket.once('close', () => peers.delete(socket));
  });
  tcp.listen(0, '127.0.0.1');
  await once(tcp, 'listening');
  const ws = new WebSocket(`${proxy.origin.replace('http:', 'ws:')}/ws-net`);
  ws.binaryType = 'arraybuffer';
  const queue = [];
  let wake;
  ws.addEventListener('message', ({ data }) => { queue.push(readFrame(new Uint8Array(data))); wake?.(); });
  const opened = once(ws, 'open');
  const port = tcp.address().port;
  async function next(type, id) {
    for (;;) {
      const index = queue.findIndex(event => event?.type === type && event.id === id);
      if (index >= 0) return queue.splice(index, 1)[0].body;
      await new Promise(resolve => { wake = resolve; });
    }
  }
  try {
    await opened;
    ws.send(netFrame(Net.DNS_RESOLVE, 1, targetBody('localhost', port, 4)));
    assert(wireText(await next(Net.DNS_RESULT, 1)).split('\n').includes('127.0.0.1'));
    ws.send(netFrame(Net.TCP_CONNECT, 2, targetBody('127.0.0.1', port)));
    assert.equal(readEndpoints(await next(Net.CONNECTED, 2)).peer.port, port);
    ws.send(netFrame(Net.TCP_SEND, 2, Uint8Array.of(0, 1, 0xff)));
    assert.deepEqual(await next(Net.DATA, 2), Uint8Array.of(0, 1, 0xff));
    ws.send(netFrame(Net.TCP_SHUTDOWN, 2, Uint8Array.of(1)));
    assert.equal(wireText(await next(Net.DATA, 2)), 'fin');
    await next(Net.EOF, 2);
    ws.send(netFrame(Net.TCP_CONNECT, 3, targetBody('127.0.0.1', port)));
    await next(Net.CONNECTED, 3);
    const active = [...peers].map(socket => once(socket, 'close'));
    assert(active.length > 0);
    ws.close();
    await Promise.all(active);
  } finally {
    ws.close();
    await proxy.close();
    for (const socket of peers) socket.destroy();
    await new Promise(done => tcp.close(done));
  }
});
