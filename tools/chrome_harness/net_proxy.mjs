import { createHash } from 'node:crypto';
import { lookup } from 'node:dns/promises';
import { createConnection } from 'node:net';

import { Errno, Net, endpointBody, frameOverhead, maxConnections, maxDataBytes, maxDnsAddresses,
  maxFrameBytes, netFrame, readFrame, readTarget, readUint, uintBody, windowBytes,
  wireBytes } from '../../web/launcher/net_bridge_protocol.mjs';

const websocketGuid = '258EAFA5-E914-47DA-95CA-C5AB0DC85B11';
const connectTimeoutMs = 30_000;
const maxWebSocketQueue = 512 * 1024;
const maxClients = 32;
const maxDnsRequests = 64;

function webSocketFrame(opcode, data = new Uint8Array(0)) {
  const length = data.byteLength;
  const header = length < 126 ? 2 : length <= 65535 ? 4 : 10;
  const frame = Buffer.allocUnsafe(header + length);
  frame[0] = 0x80 | opcode;
  frame[1] = header === 2 ? length : header === 4 ? 126 : 127;
  if (header === 4) frame.writeUInt16BE(length, 2);
  if (header === 10) frame.writeBigUInt64BE(BigInt(length), 2);
  frame.set(data, header);
  return frame;
}

function webSocketReader(onMessage, onControl, fail) {
  let pending = Buffer.alloc(0);
  let fragments;
  let messageLength = 0;
  return chunk => {
    const bytes = pending.length ? Buffer.concat([pending, chunk]) : chunk;
    let offset = 0;
    while (bytes.length - offset >= 2) {
      const first = bytes[offset], second = bytes[offset + 1];
      const opcode = first & 0xf;
      const final = (first & 0x80) !== 0;
      const control = opcode >= 8;
      if ((first & 0x70) || !(second & 0x80) || ![0, 2, 8, 9, 10].includes(opcode) ||
          (control && (!final || (second & 0x7f) > 125))) return fail();
      let length = second & 0x7f;
      let header = 2;
      if (length === 126) {
        if (bytes.length - offset < 4) break;
        header = 4;
        length = bytes.readUInt16BE(offset + 2);
        if (length < 126) return fail();
      } else if (length === 127) {
        if (bytes.length - offset < 10) break;
        header = 10;
        const long = bytes.readBigUInt64BE(offset + 2);
        if (long < 65536n || long > BigInt(maxFrameBytes)) return fail();
        length = Number(long);
      }
      if (!control && (length + messageLength > maxFrameBytes ||
          (opcode === 0) !== Boolean(fragments))) return fail();
      const at = offset + header + 4;
      if (bytes.length - at < length) break;
      const payload = Buffer.allocUnsafe(length);
      for (let i = 0; i < length; ++i) payload[i] = bytes[at + i] ^ bytes[at - 4 + (i & 3)];
      offset = at + length;
      if (control) {
        if (!onControl(opcode, payload)) return;
      } else if (fragments || !final) {
        (fragments ??= []).push(payload);
        messageLength += length;
        // A fragmented message can also contain empty continuation frames.
        if (fragments.length > 1024) return fail();
        if (final) {
          const message = Buffer.concat(fragments, messageLength);
          fragments = undefined;
          messageLength = 0;
          if (!onMessage(message)) return fail();
        }
      } else if (!onMessage(payload)) return fail();
    }
    pending = bytes.subarray(offset);
  };
}

function proxyClient(ws, head, done) {
  const sockets = new Map();
  const dns = new Set();
  const lookups = new Map();
  let closing = false;

  function disconnect(payload) {
    if (closing) return;
    closing = true;
    for (const { socket, timer } of sockets.values()) {
      clearTimeout(timer);
      socket.destroy();
    }
    sockets.clear();
    dns.clear();
    lookups.clear();
    if (payload) {
      ws.end(webSocketFrame(8, payload));
      ws.setTimeout(1000, () => ws.destroy());
    } else ws.destroy();
  }

  const send = (type, id, body) => {
    if (closing) return;
    // TCP reads throttle sooner. Control traffic is bounded by the connection/DNS limits.
    if (ws.writableLength > 2 * maxWebSocketQueue) return disconnect();
    ws.write(webSocketFrame(2, netFrame(type, id, body)));
  };
  const error = (id, code) => send(Net.ERROR, id, uintBody(code));

  function drainReads(peer) {
    const { id, socket } = peer;
    while (!peer.closed && socket.readableLength) {
      const offered = peer.readClosed ? maxDataBytes : peer.receiveCredit - frameOverhead;
      if (!peer.readClosed && ws.writableLength >= maxWebSocketQueue) return;
      const count = Math.min(offered, maxDataBytes, socket.readableLength);
      if (count <= 0) return;
      const data = socket.read(count);
      if (!data) return;
      if (peer.readClosed) continue;
      peer.receiveCredit -= data.byteLength + frameOverhead;
      send(Net.DATA, id, data);
    }
    if (!peer.closed && !socket.readableEnded) socket.read(0);
  }

  function open(id, target) {
    if (sockets.size >= maxConnections) return error(id, Errno.EMFILE);
    const socket = createConnection({ host: target.host, port: target.port, allowHalfOpen: true });
    const peer = { id, socket, receiveCredit: windowBytes, writeCredit: windowBytes,
      connected: false, closed: false, readClosed: false, writeClosed: false, failed: false };
    sockets.set(id, peer);
    peer.timer = setTimeout(() => socket.destroy(Object.assign(new Error('TCP connect timed out'),
      { code: 'ETIMEDOUT' })), connectTimeoutMs);
    socket.on('connect', () => {
      clearTimeout(peer.timer);
      if (peer.closed) return;
      peer.connected = true;
      send(Net.CONNECTED, id, endpointBody(
        { address: socket.localAddress, port: socket.localPort },
        { address: socket.remoteAddress, port: socket.remotePort }));
    });
    socket.on('readable', () => drainReads(peer));
    socket.on('end', () => { if (!peer.closed && !peer.readClosed) send(Net.EOF, id); });
    socket.on('error', cause => {
      peer.failed = true;
      if (!peer.closed) error(id, Errno[cause.code] ?? Errno.EHOSTUNREACH);
    });
    socket.on('close', () => {
      clearTimeout(peer.timer);
      sockets.delete(id);
    });
  }

  function resolve(id, target) {
    if (dns.size >= maxDnsRequests) return error(id, Errno.EAGAIN);
    dns.add(id);
    const key = `${target.family}:${target.host.toLowerCase()}`;
    let pending = lookups.get(key);
    if (!pending) {
      pending = lookup(target.host, { all: true, family: target.family })
        .finally(() => lookups.delete(key));
      lookups.set(key, pending);
    }
    void pending.then(addresses => {
      const ips = [...new Set(addresses.map(item => item.address))].slice(0, maxDnsAddresses);
      send(Net.DNS_RESULT, id, wireBytes(ips.join('\n')));
    }, cause => error(id, cause.code === 'ENOTFOUND' ? Errno.ENOENT : Errno[cause.code] ?? Errno.EIO))
      .finally(() => dns.delete(id));
  }

  function command(packet) {
    const frame = readFrame(packet);
    if (!frame || closing) return false;
    const { type, id, body } = frame;
    if (type === Net.DNS_RESOLVE || type === Net.TCP_CONNECT) {
      const target = readTarget(body);
      if (!target || sockets.has(id) || dns.has(id)) return false;
      if (type === Net.DNS_RESOLVE) resolve(id, target);
      else if (target.port) open(id, target);
      else error(id, Errno.EINVAL);
      return true;
    }
    const peer = sockets.get(id);
    if (type === Net.TCP_CLOSE && !body.length) {
      if (peer) {
        peer.closed = true;
        if (peer.connected) peer.socket.destroySoon();
        else peer.socket.destroy();
      }
    } else if (type === Net.TCP_SEND && body.length) {
      if (!peer || !peer.connected || peer.writeClosed || peer.closed || peer.failed) {
        error(id, Errno.EPIPE);
        return true;
      }
      const charge = body.length + frameOverhead;
      if (charge > peer.writeCredit) return false;
      peer.writeCredit -= charge;
      peer.socket.write(body, cause => {
        peer.writeCredit += charge;
        if (!cause && !peer.closed && !peer.failed) send(Net.WRITTEN, id, uintBody(charge));
      });
    } else if (type === Net.TCP_CREDIT && body.length === 4) {
      if (!peer || peer.closed) return true;
      const amount = readUint(body);
      if (!amount || amount > windowBytes - peer.receiveCredit) return false;
      peer.receiveCredit += amount;
      drainReads(peer);
    } else if (type === Net.TCP_SHUTDOWN && body.length === 1 && body[0] <= 2) {
      if (!peer || peer.closed) return true;
      if (body[0] !== 1) {
        peer.readClosed = true;
        drainReads(peer);
      }
      if (body[0] !== 0 && !peer.writeClosed) {
        peer.writeClosed = true;
        peer.socket.end();
      }
    } else if (type === Net.TCP_OPTION && body.length === 2 && body[1] <= 1) {
      if (![1, 2].includes(body[0])) return false;
      if (body[0] === 1) peer?.socket.setNoDelay(Boolean(body[1]));
      else peer?.socket.setKeepAlive(Boolean(body[1]));
    } else return false;
    return true;
  }

  const protocolError = () => disconnect(Uint8Array.of(0x03, 0xea)); // RFC 6455 code 1002.
  const control = (opcode, payload) => {
    if (opcode === 8) {
      if (payload.length === 1) protocolError();
      else disconnect(payload);
      return false;
    }
    if (opcode === 9) {
      if (ws.writableLength > 2 * maxWebSocketQueue) { disconnect(); return false; }
      ws.write(webSocketFrame(10, payload));
    }
    return true;
  };
  const read = webSocketReader(command, control, protocolError);
  ws.setNoDelay(true);
  ws.on('data', read);
  ws.on('drain', () => {
    for (const peer of sockets.values()) drainReads(peer);
  });
  ws.on('error', () => disconnect());
  ws.on('end', () => disconnect());
  ws.once('close', () => {
    disconnect();
    done();
  });
  if (head.length) read(head);
  return () => { disconnect(); ws.destroy(); };
}

export function installNetworkProxy(server) {
  const clients = new Set();
  server.on('upgrade', (request, socket, head) => {
    const reject = (status = '400 Bad Request') => {
      socket.once('error', () => socket.destroy());
      socket.end(`HTTP/1.1 ${status}\r\nConnection: close\r\n\r\n`);
    };
    if (request.url !== '/ws-net') return reject('404 Not Found');
    const { host, origin, upgrade, connection, 'sec-websocket-version': version,
      'sec-websocket-key': key } = request.headers;
    const { port } = server.address();
    const allowedHosts = ['127.0.0.1', 'localhost'].map(name => port === 80 ? name : `${name}:${port}`);
    if (!allowedHosts.includes(host) || (origin !== undefined && origin !== `http://${host}`))
      return reject('403 Forbidden');
    if (clients.size >= maxClients) return reject('503 Service Unavailable');
    if (request.method !== 'GET' || upgrade?.toLowerCase() !== 'websocket' ||
        !connection?.toLowerCase().split(',').some(part => part.trim() === 'upgrade') ||
        version !== '13' || !/^[A-Za-z0-9+/]{22}==$/.test(key ?? '') ||
        Buffer.from(key, 'base64').toString('base64') !== key) return reject();
    const accept = createHash('sha1').update(key + websocketGuid).digest('base64');
    socket.write('HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n' +
                 `Sec-WebSocket-Accept: ${accept}\r\n\r\n`);
    const stop = proxyClient(socket, head, () => clients.delete(stop));
    clients.add(stop);
  });

  return () => { for (const stop of clients) stop(); };
}
