import { createHash } from 'node:crypto';
import { createSocket } from 'node:dgram';
import { lookup } from 'node:dns/promises';
import { createConnection, isIP } from 'node:net';

import { Errno, Net, endpointBody, frameOverhead, maxDataBytes, maxDnsAddresses,
  maxFrameBytes, netFrame, readFrame, readTarget, readUdpPacket, readUdpTarget, readUint,
  targetBody, udpPacketBody, uintBody, windowBytes, wireBytes } from '../../web/launcher/net_bridge_protocol.mjs';

const websocketGuid = '258EAFA5-E914-47DA-95CA-C5AB0DC85B11';
const connectTimeoutMs = 30_000;
const maxWebSocketQueue = 512 * 1024;
const maxClients = 32;
const maxDnsRequests = 64;
const maxDatagramSockets = 128;
const maxDatagramPeers = 64;

function ipKey(address) {
  if (isIP(address) === 4) return address;
  const [host, zone] = address.split('%');
  const ip = new URL(`http://[${host}]/`).hostname.slice(1, -1);
  const mapped = /^::ffff:([a-f0-9]{1,4}):([a-f0-9]{1,4})$/.exec(ip);
  if (mapped) {
    const hi = parseInt(mapped[1], 16), lo = parseInt(mapped[2], 16);
    return [hi >>> 8, hi & 255, lo >>> 8, lo & 255].join('.');
  }
  return zone ? `${ip}%${zone}` : ip;
}

const loopback = ip => ip === '::1' || ip.startsWith('127.');
const endpointKey = (ip, port) => `${ip}/${port}`;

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
  const datagrams = new Map();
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
    for (const peer of datagrams.values()) closeDatagram(peer);
    dns.clear();
    lookups.clear();
    if (payload) {
      ws.end(webSocketFrame(8, payload));
      ws.setTimeout(1000, () => ws.destroy());
    } else ws.destroy();
  }

  const send = (type, id, body) => {
    if (closing) return;
    // TCP reads throttle sooner. The transport also checks the queue before sending control traffic.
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

  const udpError = (id, code) => send(Net.UDP_ERROR, id, uintBody(code));
  const udpErrno = cause => Errno[cause.code] ?? Errno.EIO;

  function closeUdpSocket(socket) {
    try { socket.close(); }
    catch (cause) { if (cause.code !== 'ERR_SOCKET_DGRAM_NOT_RUNNING') throw cause; }
  }

  function closeDatagram(peer) {
    if (peer.closed) return;
    peer.closed = true;
    peer.queued.length = 0;
    datagrams.delete(peer.id);
    closeUdpSocket(peer.socket);
  }

  function setDatagramPeer(peer, target) {
    peer.target = target;
    peer.connected = target && endpointKey(ipKey(target.host), target.port);
  }

  async function routeDatagram(peer, target) {
    let probe;
    try {
      // A UDP connect selects the local route without transmitting a packet.
      // Keep the forwarding socket unconnected so sendto can select another peer.
      probe = createSocket({ type: peer.family === 4 ? 'udp4' : 'udp6', ipv6Only: peer.ipv6Only });
      await new Promise((resolve, reject) => {
        probe.once('error', reject);
        probe.connect(target.port, target.host, cause => cause ? reject(cause) : resolve());
      });
      if (peer.closed || peer.route !== target) return;
      const { address } = probe.address();
      const { port } = peer.socket.address();
      setDatagramPeer(peer, target);
      send(Net.UDP_ROUTED, peer.id, targetBody(address, port, peer.family));
    } catch (cause) {
      if (!peer.closed && peer.route === target) send(Net.UDP_ROUTE_ERROR, peer.id, uintBody(udpErrno(cause)));
    } finally {
      if (probe) closeUdpSocket(probe);
      if (peer.route === target) peer.route = undefined;
    }
  }

  function writeDatagram(peer, data, target, charge) {
    const key = endpointKey(ipKey(target.host), target.port);
    peer.destinations.delete(key);
    peer.destinations.add(key);
    if (peer.destinations.size > maxDatagramPeers) peer.destinations.delete(peer.destinations.values().next().value);
    const done = cause => {
      peer.writeCredit += charge;
      if (peer.closed) return;
      if (cause) udpError(peer.id, udpErrno(cause));
      send(Net.WRITTEN, peer.id, uintBody(charge));
    };
    try { peer.socket.send(data, target.port, target.host, done); }
    catch (cause) { done(cause); }
  }

  function openDatagram(id, target, flags) {
    const ip = ipKey(target.host);
    // Wildcard binds can receive outbound replies on any interface. Keep
    // unsolicited input on loopback and prevent binds to host interface addresses.
    if (!loopback(ip) && ip !== '0.0.0.0' && ip !== '::') return udpError(id, Errno.EADDRNOTAVAIL);
    if (datagrams.size >= maxDatagramSockets) return udpError(id, Errno.EMFILE);
    let socket;
    try {
      socket = createSocket({ type: target.family === 4 ? 'udp4' : 'udp6',
        sendBufferSize: maxDataBytes, recvBufferSize: windowBytes,
        reuseAddr: Boolean(flags & 1), ipv6Only: Boolean(flags & 2) });
    } catch (cause) { return udpError(id, udpErrno(cause)); }
    const peer = { id, socket, family: target.family, ipv6Only: Boolean(flags & 2),
      destinations: new Set(), queued: [], receiveCredit: windowBytes, writeCredit: windowBytes };
    datagrams.set(id, peer);
    const failed = cause => {
      if (peer.closed) return;
      udpError(id, udpErrno(cause));
      if (!peer.bound) closeDatagram(peer);
    };
    socket.on('error', failed);
    socket.on('message', (data, { address, port, family }) => {
      if (peer.closed) return;
      const ip = ipKey(address);
      const source = endpointKey(ip, port);
      if (peer.connected ? source !== peer.connected : !loopback(ip) && !peer.destinations.has(source)) return;
      const charge = data.length + frameOverhead;
      if (charge > peer.receiveCredit || ws.writableLength >= maxWebSocketQueue) return;
      peer.receiveCredit -= charge;
      send(Net.UDP_DATA, id, udpPacketBody(data, { host: address, port, family: family === 'IPv4' ? 4 : 6 }));
    });
    try {
      socket.bind(target.port, target.host, () => {
        if (peer.closed) return;
        peer.bound = true;
        const { address, port } = socket.address();
        send(Net.UDP_BOUND, id, targetBody(address, port, peer.family));
        if (peer.route) void routeDatagram(peer, peer.route);
        for (const [data, destination, charge] of peer.queued) writeDatagram(peer, data, destination, charge);
        peer.queued.length = 0;
      });
    } catch (cause) { failed(cause); }
  }

  function datagramCommand(type, id, body) {
    const peer = datagrams.get(id);
    if (type === Net.UDP_BIND) {
      const flags = body[0], target = readUdpTarget(body.subarray(1));
      if (!target || flags > 3 || isIP(target.host) !== target.family ||
          peer || sockets.has(id) || dns.has(id)) return false;
      openDatagram(id, target, flags);
    } else if (type === Net.UDP_CLOSE && !body.length) {
      if (peer) closeDatagram(peer);
    } else if (type === Net.UDP_CREDIT && body.length === 4) {
      if (!peer) return true;
      const credit = readUint(body);
      if (!credit || credit > windowBytes - peer.receiveCredit) return false;
      peer.receiveCredit += credit;
    } else if (type === Net.UDP_CONNECT || type === Net.UDP_CONNECT_ROUTE) {
      const target = body.length ? readUdpTarget(body) : undefined;
      if (target === null || type === Net.UDP_CONNECT_ROUTE && !target ||
          target && (!target.port || isIP(target.host) !== target.family)) return false;
      if (peer) {
        if (target && target.family !== peer.family) return false;
        if (type === Net.UDP_CONNECT_ROUTE) {
          if (peer.route) return false;
          peer.route = target;
          if (peer.bound) void routeDatagram(peer, target);
        } else {
          peer.route = undefined;
          setDatagramPeer(peer, target);
        }
      }
    } else if (type === Net.UDP_SEND) {
      const packet = readUdpPacket(body);
      if (!packet) return false;
      if (!peer) return true; // A bind can fail while sends are in flight.
      const { data, endpoint } = packet;
      const target = endpoint ?? peer.target;
      if (!target) {
        udpError(id, Errno.EDESTADDRREQ);
        send(Net.WRITTEN, id, uintBody(data.length + frameOverhead));
        return true;
      }
      if (!target.port || target.family !== peer.family || isIP(target.host) !== target.family) return false;
      const charge = data.length + frameOverhead;
      if (charge > peer.writeCredit) return false;
      peer.writeCredit -= charge;
      const ipv4 = isIP(ipKey(target.host)) === 4;
      const error = peer.ipv6Only && ipv4 ? Errno.ENETUNREACH :
        data.length > (ipv4 ? 65507 : 65527) ? Errno.EMSGSIZE : 0;
      if (error) {
        peer.writeCredit += charge;
        udpError(id, error);
        send(Net.WRITTEN, id, uintBody(charge));
      } else if (peer.bound) writeDatagram(peer, data, target, charge);
      else peer.queued.push([data, target, charge]);
    } else return false;
    return true;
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
    if (type >= Net.UDP_BIND && type <= Net.UDP_CONNECT_ROUTE) return datagramCommand(type, id, body);
    if (type === Net.DNS_RESOLVE || type === Net.TCP_CONNECT) {
      const target = readTarget(body);
      if (!target || sockets.has(id) || datagrams.has(id) || dns.has(id)) return false;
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
