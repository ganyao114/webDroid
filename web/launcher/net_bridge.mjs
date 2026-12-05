import { BridgeState, Errno, FrameRing, Net, Signal, closeNetworkTransport, frameOverhead, guestIdBit,
  maxDataBytes, maxDatagramBytes, maxUdpTargetBytes, netFrame, readEndpoints, readFrame, readTarget,
  readUdpPacket, readUdpTarget, readUint, signalCount, targetBody, udpBindBody, udpPacketBody, uintBody,
  wake, windowBytes } from './net_bridge_protocol.mjs';

const State = Object.freeze({ NEW: 0, CONNECTING: 1, CONNECTED: 2, FAILED: 3, LISTENING: 4 });
const pollIn = 0x041, pollOut = 0x104, pollError = 0x008, pollHangup = 0x010, pollReadHangup = 0x2000;
const dnsTimeout = 30_000;

function loopbackAddress(host) {
  const address = host.replace(/^::ffff:/, '');
  if (address.startsWith('127.') || address === '::1') return address;
  if (address === '0.0.0.0') return '127.0.0.1';
  if (address === '::') return '::1';
}

class StreamSocket {
  #chunks = [];
  #received = 0;
  #receiveCost = 0;
  #head = 0;
  #sendCredit = windowBytes;
  #state = State.NEW;
  #error = 0;
  #failure = 0;
  #readClosed = false;
  #writeClosed = false;
  #eof = false;
  #pair;
  #remote = false;
  #pending = [];
  #backlog = 0;
  #options = new Map([['1:7', windowBytes], ['1:8', windowBytes], ['1:18', 1], ['6:2', 1460]]);
  #timeouts = [[0, 0], [0, 0]];
  #linger = [0, 0];
  #kernelNotifiers;
  #kernelMask = 0;

  constructor(bridge, id, family) {
    this.bridge = bridge;
    this.id = id;
    this.family = family;
    this.local = { host: family === 1 ? '' : family === 10 ? '::' : '0.0.0.0', port: 0 };
    this.references = 1;
  }

  pairWith(other) {
    this.#pair = other;
    this.peer = other.local;
    this.#state = State.CONNECTED;
    this.publishReadiness(0, true);
  }

  bind(family, host, port) {
    if (this.#state !== State.NEW || this.local.port) return -Errno.EINVAL;
    if (this.family !== family) return -Errno.EAFNOSUPPORT;
    if (!loopbackAddress(host)) return -Errno.EADDRNOTAVAIL;
    return this.bridge.bind(this, host, port);
  }

  listen(backlog) {
    if (this.family === 1 || (this.#state !== State.NEW && this.#state !== State.LISTENING)) return -Errno.EINVAL;
    if (!this.local.port) {
      const status = this.bind(this.family, this.local.host, 0);
      if (status < 0) return status;
    }
    this.#backlog = Math.max(1, backlog);
    this.#state = State.LISTENING;
    this.publishReadiness();
    return 0;
  }

  accepts(host, port) {
    if (this.#state !== State.LISTENING || this.local.port !== port) return false;
    const ipv6 = host.includes(':');
    if (this.local.host === '0.0.0.0') return !ipv6;
    if (this.local.host === '::') return ipv6 || !this.#options.get('41:26');
    return loopbackAddress(this.local.host) === host;
  }

  enqueue(peer) {
    if (this.#pending.length >= this.#backlog) return false;
    this.#pending.push(peer);
    this.publishReadiness(pollIn, true);
    return true;
  }

  accept() {
    if (this.#state !== State.LISTENING) return -Errno.EINVAL;
    const accepted = this.#pending.shift() ?? -Errno.EAGAIN;
    this.publishReadiness();
    return accepted;
  }

  get remote() { return this.#remote; }

  connect(family, host, port) {
    this.bridge.pump();
    if (this.#state === State.CONNECTED) return -Errno.EISCONN;
    if (this.#state === State.CONNECTING) return -Errno.EALREADY;
    if (this.#state === State.FAILED) return -this.#failure;
    if (this.#state !== State.NEW) return -Errno.EINVAL;
    if (family !== this.family) {
      if (this.family !== 10 || family !== 2) return -Errno.EAFNOSUPPORT;
      host = `::ffff:${host}`;
    }
    if (this.family === 10 && this.#options.get('41:26') && host.toLowerCase().startsWith('::ffff:'))
      return -Errno.ENETUNREACH;
    const local = this.bridge.connectLocal(this, host, port);
    if (local !== undefined) return local;
    if (this.bridge.closed) return -Errno.ENETDOWN;
    const target = targetBody(host, port);
    if (!readTarget(target) || !port) return -Errno.EINVAL;
    if (!this.bridge.command(Net.TCP_CONNECT, this.id, target)) return -Errno.ENOBUFS;
    this.#state = State.CONNECTING;
    this.#remote = true;
    this.bridge.trackSocketWrites(this);
    this.publishReadiness();
    if (this.#options.get('6:1')) this.#setRemoteOption(1, 1);
    if (this.#options.get('1:9')) this.#setRemoteOption(2, 1);
    return -Errno.EINPROGRESS;
  }

  event(type, body, local = false) {
    let pulses = 0;
    if (type === Net.CONNECTED && this.#state === State.CONNECTING) {
      const endpoints = readEndpoints(body);
      if (!endpoints) return this.fail(Errno.EIO);
      Object.assign(this, endpoints);
      this.#state = State.CONNECTED;
    } else if (type === Net.DATA && !this.#readClosed) {
      if (!body.byteLength || this.#receiveCost + body.byteLength + frameOverhead > windowBytes)
        return this.fail(Errno.EIO);
      this.#chunks.push(body);
      this.#received += body.byteLength;
      this.#receiveCost += body.byteLength + frameOverhead;
      pulses = pollIn;
    } else if (type === Net.WRITTEN && body.byteLength === 4) {
      this.#sendCredit = Math.min(windowBytes, this.#sendCredit + readUint(body));
      pulses = pollOut;
    } else if (type === Net.EOF) {
      this.#eof = true;
    } else if (type === Net.ERROR && body.byteLength === 4) {
      this.fail(readUint(body) || Errno.EIO);
    }
    this.publishReadiness(pulses, local);
  }

  fail(error) {
    if (this.#state === State.FAILED) return;
    this.#error = this.#failure = error;
    this.#state = State.FAILED;
    this.publishReadiness();
  }

  #writeSize() {
    return Math.min(maxDataBytes, this.#sendCredit - frameOverhead,
      this.#options.get('1:7'), this.#pair ? maxDataBytes : this.bridge.sendSpace());
  }

  send(source, flags, nonblocking, cooperative = false) {
    if (flags & 1) return -Errno.EOPNOTSUPP; // TCP urgent data.
    if (!source.length) return 0;
    const timeout = cooperative || nonblocking || (flags & 0x40) ? 0 : this.#timeout(1) || Infinity;
    const result = this.bridge.wait(() => {
      if (this.#state === State.CONNECTING) return undefined;
      if (this.#state === State.FAILED) return -this.#takeError(Errno.EPIPE);
      if (this.#state !== State.CONNECTED) return -Errno.ENOTCONN;
      if (this.#writeClosed || this.#pair?.#readClosed) return -Errno.EPIPE;
      const count = Math.min(source.byteLength, this.#writeSize());
      if (count <= 0) return undefined;
      const bytes = source.subarray(0, count);
      if (this.#pair) this.#pair.event(Net.DATA, bytes.slice(), true);
      else if (!this.bridge.writeData(this.id, bytes)) return undefined;
      this.#sendCredit -= count + frameOverhead;
      return count;
    }, timeout);
    this.publishReadiness();
    return result;
  }

  receive(target, flags, nonblocking, cooperative = false) {
    if (flags & 1) return -Errno.EOPNOTSUPP;
    if (!target.length) return 0;
    const peek = (flags & 2) !== 0;
    const immediate = nonblocking || (flags & 0x40);
    const waitAll = !immediate && (flags & 0x100);
    const wanted = peek || (waitAll && cooperative) ? Math.min(target.length, windowBytes - 2 * frameOverhead)
      : target.length;
    let done = 0;
    const result = this.bridge.wait(() => {
      if (this.#state === State.NEW) return -Errno.ENOTCONN;
      const ended = this.#eof || this.#readClosed || this.#state === State.FAILED;
      const minimum = waitAll && (peek || cooperative) ? wanted : Math.min(wanted - done, this.#options.get('1:18'));
      if (this.#received && (immediate || ended || this.#received >= minimum ||
          this.#receiveCost + frameOverhead >= windowBytes)) {
        done += this.#copy(target.subarray(done, wanted), peek);
        if (!waitAll || peek || cooperative || done === wanted) return done;
      }
      if (this.#state === State.FAILED && !this.#received)
        return done || -this.#takeError(this.#failure);
      if (ended) return done;
      return undefined;
    }, immediate || cooperative ? 0 : this.#timeout(0) || Infinity);
    this.publishReadiness();
    return done || result;
  }

  #copy(target, peek) {
    let credit = 0, copied = 0, index = 0, head = this.#head;
    while (copied < target.byteLength && index < this.#chunks.length) {
      const chunk = this.#chunks[index];
      const count = Math.min(target.byteLength - copied, chunk.byteLength - head);
      target.set(chunk.subarray(head, head + count), copied);
      copied += count;
      // TLS can consume a record header separately from its body. Reopen
      // the byte window even while this chunk still occupies a queue entry.
      credit += count;
      head += count;
      if (head === chunk.byteLength) {
        credit += frameOverhead;
        ++index;
        head = 0;
      }
    }
    if (!peek) {
      if (index) this.#chunks.splice(0, index);
      this.#head = head;
      this.#received -= copied;
      this.#receiveCost -= credit;
      if (credit && this.#pair) {
        this.#pair.#sendCredit += credit;
        this.#pair.publishReadiness(pollOut, true);
      } else if (credit && !this.#eof && this.#state === State.CONNECTED &&
               !this.bridge.command(Net.TCP_CREDIT, this.id, uintBody(credit))) this.bridge.close();
    }
    return copied;
  }

  setKernelNotifier(key, notify) {
    if (!notify) {
      this.#kernelNotifiers?.delete(key);
      return;
    }
    this.#kernelNotifiers ??= new Map();
    this.#kernelNotifiers.set(key, notify);
    if (this.#remote) this.bridge.trackSocketWrites(this);
    this.#kernelMask = this.#readiness();
    notify(this.#kernelMask, 0, false);
  }

  publishReadiness(pulses = 0, local = false) {
    if (!this.#kernelNotifiers?.size) return;
    const mask = this.#readiness();
    pulses &= mask;
    if (mask === this.#kernelMask && !pulses) return;
    this.#kernelMask = mask;
    for (const notify of this.#kernelNotifiers.values()) notify(mask, pulses, local);
  }

  poll() {
    this.bridge.pump();
    return this.#readiness();
  }

  #readiness() {
    if (this.#state === State.LISTENING) return this.#pending.length ? pollIn : 0;
    if (this.#state === State.FAILED)
      return pollIn | pollOut | pollHangup | pollReadHangup | (this.#error ? pollError : 0);
    if (this.#state !== State.CONNECTED) return 0;
    const end = this.#eof || this.#readClosed;
    return (this.#received >= this.#options.get('1:18') || end ||
      this.#receiveCost + frameOverhead >= windowBytes ? pollIn : 0) |
      (this.#writeClosed || this.#pair?.#readClosed || this.#writeSize() > 0 ? pollOut : 0) |
      (end ? pollReadHangup : 0) | (end && this.#writeClosed ? pollHangup : 0);
  }

  bytesAvailable() {
    this.bridge.pump();
    return this.#received;
  }

  shutdown(how) {
    if (how < 0 || how > 2) return -Errno.EINVAL;
    this.bridge.pump();
    if (this.#state !== State.CONNECTED) return -Errno.ENOTCONN;
    if (!this.#pair && !this.bridge.command(Net.TCP_SHUTDOWN, this.id, Uint8Array.of(how))) return -Errno.ENOBUFS;
    if (how !== 1) {
      this.#readClosed = true;
      this.#chunks = [];
      this.#received = this.#receiveCost = this.#head = 0;
    }
    if (how !== 0) {
      this.#writeClosed = true;
      if (this.#pair) this.#pair.#eof = true;
    }
    this.#pair?.publishReadiness(0, true);
    this.publishReadiness();
    return 0;
  }

  #takeError(fallback) {
    const error = this.#error;
    this.#error = 0;
    this.publishReadiness();
    return error || fallback;
  }

  #timeout(index) {
    const [seconds, micros] = this.#timeouts[index];
    return seconds * 1000 + micros / 1000;
  }

  timeout(index, values) {
    if (!values) return this.#timeouts[index];
    if (values[0] < 0 || values[1] < 0 || values[1] >= 1_000_000) return -Errno.EINVAL;
    this.#timeouts[index] = values;
    return 0;
  }

  #setRemoteOption(option, value) {
    return this.bridge.command(Net.TCP_OPTION, this.id, Uint8Array.of(option, value ? 1 : 0));
  }

  option(level, option, values) {
    if (this.family === 1 && level !== 1) return -Errno.ENOPROTOOPT;
    if (level === 1 && option === 13) {
      if (!values) return this.#linger;
      this.#linger = values;
      return 0;
    }
    if (level === 1 && [3, 4, 19, 30].includes(option)) {
      if (values) return -Errno.ENOPROTOOPT;
      this.bridge.pump();
      return [option === 4 ? this.#takeError(0) : option === 30 ? Number(this.#state === State.LISTENING) : 1];
    }
    const supported = (level === 1 && [2, 7, 8, 9, 15, 18].includes(option)) ||
      (level === 6 && [1, 2].includes(option)) || (level === 41 && option === 26 && this.family === 10);
    if (!supported) return -Errno.ENOPROTOOPT;
    const key = `${level}:${option}`;
    if (!values) return [this.#options.get(key) ?? 0];
    const value = values[0];
    if (value < 0) return -Errno.EINVAL;
    const remote = level === 6 && option === 1 ? 1 : level === 1 && option === 9 ? 2 : 0;
    if (remote && this.#remote && !this.#setRemoteOption(remote, value)) return -Errno.ENOBUFS;
    const bounded = level === 1 && [7, 8, 18].includes(option);
    this.#options.set(key, bounded ? Math.max(1, Math.min(value, windowBytes - 4 * frameOverhead)) : value);
    this.publishReadiness();
    return 0;
  }

  close() {
    if (--this.references) return;
    for (const pending of this.#pending) pending.close();
    this.#pending.length = 0;
    if (this.#pair) {
      this.#readClosed = this.#writeClosed = true;
      this.#chunks = [];
      this.#pair.#eof = true;
      this.#pair.publishReadiness(0, true);
    } else if (this.#remote && !this.bridge.closed && !this.bridge.command(Net.TCP_CLOSE, this.id)) {
      this.bridge.close();
    }
    this.bridge.release(this);
  }
}

class DatagramSocket {
  #pending = [];
  #receiveCost = 0;
  #sendCredit = windowBytes;
  #binding = false;
  #boundAddress;
  #route;
  #routedAddress;
  #routeError = 0;
  #error = 0;
  #failure = 0;
  #readClosed = false;
  #writeClosed = false;
  #options = new Map([['1:7', windowBytes], ['1:8', windowBytes]]);
  #timeouts = [[0, 0], [0, 0]];
  #notifiers = new Map();
  #mask = 0;

  constructor(bridge, id, family) {
    this.bridge = bridge;
    this.id = id;
    this.family = family;
    this.wireFamily = family === 10 ? 6 : 4;
    this.#boundAddress = { host: family === 10 ? '::' : '0.0.0.0', port: 0 };
    this.references = 1;
  }

  get local() { return this.#routedAddress ?? this.#boundAddress; }
  get remote() { return this.#binding || this.local.port !== 0; }

  #startBind(host, port) {
    if (!loopbackAddress(host)) return -Errno.EADDRNOTAVAIL;
    const flags = Number(Boolean(this.#options.get('1:2'))) | (this.#options.get('41:26') ? 2 : 0);
    const body = udpBindBody(host, port, this.wireFamily, flags);
    if (!readUdpTarget(body.subarray(1))) return -Errno.EINVAL;
    if (!this.bridge.command(Net.UDP_BIND, this.id, body)) return -Errno.ENETDOWN;
    this.#binding = true;
    this.bridge.trackSocketWrites(this);
    return 0;
  }

  #bound(cooperative) {
    const timeout = cooperative ? 0 : dnsTimeout;
    return this.bridge.wait(() => {
      if (this.#binding || this.#route) return undefined;
      if (this.#routeError || !this.local.port) return -this.#takeError(Errno.EIO);
      return 0;
    }, timeout, cooperative ? -Errno.EINPROGRESS : -Errno.ETIMEDOUT);
  }

  bind(family, host, port, cooperative = false) {
    this.bridge.pump();
    if (this.remote) return -Errno.EINVAL;
    if (this.family !== family) return -Errno.EAFNOSUPPORT;
    if (!Number.isInteger(port) || port < 0 || port > 65535) return -Errno.EINVAL;
    this.#error = 0;
    return this.#startBind(host, port) || this.#bound(cooperative);
  }

  #target(family, host, port) {
    if (family !== this.family) {
      if (this.family !== 10 || family !== 2) return -Errno.EAFNOSUPPORT;
      host = `::ffff:${host}`;
    }
    if (!Number.isInteger(port) || port <= 0 || port > 65535) return -Errno.EINVAL;
    if (this.#options.get('41:26') && host.startsWith('::ffff:')) return -Errno.ENETUNREACH;
    if (host === '0.0.0.0' || host === '::') host = loopbackAddress(host);
    const target = readUdpTarget(targetBody(host, port, this.wireFamily));
    return target ?? -Errno.EINVAL;
  }

  connect(family, host, port, cooperative = false) {
    this.bridge.pump();
    if (this.#route) return -Errno.EALREADY;
    const target = family ? this.#target(family, host, port) : undefined;
    if (typeof target === 'number') return target;
    if (!this.remote) {
      if (!target) return 0;
      const status = this.#startBind(this.local.host, 0);
      if (status < 0) return status;
    }
    const route = target && ['0.0.0.0', '::', '::ffff:0.0.0.0'].includes(this.#boundAddress.host);
    if (!this.bridge.command(route ? Net.UDP_CONNECT_ROUTE : Net.UDP_CONNECT, this.id,
        target && targetBody(target.host, target.port, target.family)))
      return -Errno.ENETDOWN;
    this.#routeError = 0;
    if (route) this.#route = target;
    else {
      this.peer = target;
      this.#routedAddress = undefined;
    }
    this.publishReadiness();
    return this.#bound(cooperative);
  }

  #canSend(charge) {
    const outstanding = windowBytes - this.#sendCredit;
    return !this.#route && charge <= this.#sendCredit &&
      (!outstanding || outstanding + charge <= this.#options.get('1:7')) &&
      this.bridge.sendSpace() >= 1 + maxUdpTargetBytes + maxDatagramBytes;
  }

  #wait(check, flags, index, nonblocking, cooperative) {
    const [seconds, micros] = this.#timeouts[index];
    const timeout = nonblocking || cooperative || (flags & 0x40) ? 0 : (seconds * 1000 + micros / 1000) || Infinity;
    return this.bridge.wait(check, timeout);
  }

  send(source, flags, nonblocking, cooperative = false) {
    return this.sendTo(source, undefined, flags, nonblocking, cooperative);
  }

  sendTo(source, destination, flags = 0, nonblocking = false, cooperative = false) {
    if (flags & 1) return -Errno.EOPNOTSUPP;
    const target = destination && this.#target(destination.family, destination.host, destination.port);
    if (typeof target === 'number') return target;
    return this.#wait(() => {
      if (this.#error || this.#failure) return -this.#takeError(this.#failure);
      if (this.#route) return undefined;
      const peer = target ?? this.peer;
      if (!peer) return -Errno.EDESTADDRREQ;
      if (this.#writeClosed) return -Errno.EPIPE;
      if (source.length > (peer.family === 4 || peer.host.startsWith('::ffff:') ? 65507 : maxDatagramBytes))
        return -Errno.EMSGSIZE;
      const charge = source.length + frameOverhead;
      if (!this.remote) {
        const status = this.#startBind(this.local.host, 0);
        if (status < 0) return status;
      }
      if (!this.#canSend(charge)) return undefined;
      const body = udpPacketBody(source, target);
      if (!this.bridge.writeData(this.id, body, Net.UDP_SEND)) return undefined;
      this.#sendCredit -= charge;
      this.publishReadiness();
      return source.length;
    }, flags, 1, nonblocking, cooperative);
  }

  receive(target, flags, nonblocking, cooperative = false) {
    const result = this.receiveFrom(target, flags, nonblocking, cooperative);
    return typeof result === 'number' ? result : result.length;
  }

  receiveFrom(target, flags = 0, nonblocking = false, cooperative = false) {
    if (flags & 1) return -Errno.EOPNOTSUPP;
    return this.#wait(() => {
      const packet = this.#pending[0];
      if (!packet) {
        if (this.#error || this.#failure) return -this.#takeError(this.#failure);
        return this.#readClosed ? 0 : undefined;
      }
      const copied = Math.min(target.length, packet.data.length);
      target.set(packet.data.subarray(0, copied));
      if (!(flags & 2)) {
        const charge = packet.data.length + frameOverhead;
        this.#pending.shift();
        this.#receiveCost -= charge;
        this.bridge.command(Net.UDP_CREDIT, this.id, uintBody(charge));
        this.publishReadiness();
      }
      return { length: flags & 0x20 ? packet.data.length : copied,
        source: packet.endpoint, truncated: copied < packet.data.length };
    }, flags, 0, nonblocking, cooperative);
  }

  event(type, body) {
    if (type === Net.UDP_BOUND && this.#binding) {
      const address = readUdpTarget(body);
      if (!address?.port || address.family !== this.wireFamily) return this.fail(Errno.EIO);
      this.#boundAddress = address;
      this.#binding = false;
    } else if (type === Net.UDP_ROUTED && this.#route) {
      const address = readUdpTarget(body);
      if (!address?.port || address.port !== this.#boundAddress.port || address.family !== this.wireFamily)
        return this.fail(Errno.EIO);
      this.#routedAddress = address;
      this.peer = this.#route;
      this.#route = undefined;
    } else if (type === Net.UDP_ROUTE_ERROR && this.#route && body.length === 4) {
      this.#routeError = readUint(body) || Errno.EIO;
      this.#route = undefined;
    } else if (type === Net.UDP_DATA && this.local.port) {
      const packet = readUdpPacket(body);
      if (!packet?.endpoint?.port) return this.fail(Errno.EIO);
      const charge = packet.data.length + frameOverhead;
      if (this.#receiveCost + charge > windowBytes) return this.fail(Errno.EIO);
      if (this.#readClosed || (this.#pending.length && this.#receiveCost + charge > this.#options.get('1:8'))) {
        this.bridge.command(Net.UDP_CREDIT, this.id, uintBody(charge));
        return;
      }
      this.#pending.push(packet);
      this.#receiveCost += charge;
      return this.publishReadiness(pollIn);
    } else if (type === Net.UDP_ERROR && body.length === 4) {
      this.#error = readUint(body) || Errno.EIO;
      if (this.#binding) {
        this.#binding = false;
        this.#route = undefined;
        this.peer = undefined;
        this.#sendCredit = windowBytes;
      }
    } else if (type === Net.WRITTEN && body.length === 4) {
      this.#sendCredit = Math.min(windowBytes, this.#sendCredit + readUint(body));
      return this.publishReadiness(pollOut);
    }
    this.publishReadiness();
  }

  fail(error) {
    if (this.#failure) return;
    this.#binding = false;
    this.#route = undefined;
    this.#routeError = 0;
    this.#error = this.#failure = error;
    this.publishReadiness();
  }

  #takeError(fallback) {
    const error = this.#routeError || this.#error;
    if (this.#routeError) this.#routeError = 0;
    else this.#error = 0;
    this.publishReadiness();
    return error || fallback;
  }

  #readiness() {
    return (this.#pending.length || this.#readClosed || this.#failure ? pollIn : 0) |
      (this.#canSend(frameOverhead) || this.#writeClosed || this.#failure ? pollOut : 0) |
      (this.#error || this.#routeError ? pollError : 0) | (this.#failure ? pollHangup : 0);
  }

  setKernelNotifier(key, notify) {
    if (!notify) return this.#notifiers.delete(key);
    this.#notifiers.set(key, notify);
    this.bridge.trackSocketWrites(this);
    this.#mask = this.#readiness();
    notify(this.#mask, 0, false);
  }

  publishReadiness(pulses = 0) {
    const mask = this.#readiness();
    if (mask === this.#mask && !(pulses & mask)) return;
    this.#mask = mask;
    for (const notify of this.#notifiers.values()) notify(mask, pulses & mask, false);
  }

  poll() {
    this.bridge.pump();
    return this.#readiness();
  }

  bytesAvailable() {
    this.bridge.pump();
    return this.#pending[0]?.data.length ?? 0;
  }

  shutdown(how) {
    if (how < 0 || how > 2) return -Errno.EINVAL;
    if (!this.peer) return -Errno.ENOTCONN;
    if (how !== 1) {
      this.#readClosed = true;
      if (this.#receiveCost) this.bridge.command(Net.UDP_CREDIT, this.id, uintBody(this.#receiveCost));
      this.#pending.length = this.#receiveCost = 0;
    }
    if (how !== 0) this.#writeClosed = true;
    this.publishReadiness();
    return 0;
  }

  option(level, option, values) {
    this.bridge.pump();
    if (level === 1 && [3, 4, 19, 30].includes(option)) {
      if (values) return -Errno.ENOPROTOOPT;
      return [option === 4 ? this.#takeError(0) : option === 3 ? 2 : Number(option === 19)];
    }
    if (!(level === 1 && [2, 7, 8].includes(option)) && !(level === 41 && option === 26 && this.family === 10))
      return -Errno.ENOPROTOOPT;
    const key = `${level}:${option}`;
    if (!values) return [this.#options.get(key) ?? 0];
    if (values[0] < 0) return -Errno.EINVAL;
    this.#options.set(key, level === 1 && option !== 2 ? Math.max(1, Math.min(values[0], windowBytes)) : values[0]);
    this.publishReadiness();
    return 0;
  }

  timeout(index, values) {
    if (!values) return this.#timeouts[index];
    if (values[0] < 0 || values[1] < 0 || values[1] >= 1_000_000) return -Errno.EINVAL;
    this.#timeouts[index] = values;
    return 0;
  }

  listen() { return -Errno.EOPNOTSUPP; }
  accept() { return -Errno.EOPNOTSUPP; }

  close() {
    if (--this.references) return;
    if (this.remote) this.bridge.command(Net.UDP_CLOSE, this.id);
    this.#pending.length = 0;
    this.bridge.release(this);
  }
}

class NetBridge {
  sockets = new Map();
  #dns = new Map();
  #nextId = 0;
  #controls = [];
  #flushing = false;
  #terminated = false;
  #nativeClientSignal;
  #guest;
  #guestPools = new Set();
  #bindings = new Map();
  #ephemeral = 49152;
  #writers = new Set();
  #writeSpace = true;
  #udpWriteSpace = true;

  trackSocketWrites(socket) { this.#writers.add(socket); }

  #publishWriteSpace() {
    const space = this.sendSpace();
    const writable = space > 0, udpWritable = space >= 1 + maxUdpTargetBytes + maxDatagramBytes;
    if (this.#writeSpace === writable && this.#udpWriteSpace === udpWritable) return;
    this.#writeSpace = writable;
    this.#udpWriteSpace = udpWritable;
    for (const socket of this.#writers) socket.publishReadiness();
  }

  constructor(url, worker) {
    this.worker = worker;
    const control = new SharedArrayBuffer(signalCount * Int32Array.BYTES_PER_ELEMENT);
    const commands = FrameRing.allocate(), events = FrameRing.allocate();
    this.signals = new Int32Array(control);
    this.outgoing = new FrameRing(commands);
    this.incoming = new FrameRing(events);
    worker.addEventListener?.('error', () => this.close());
    try {
      worker.postMessage({ url, control, commands, events });
    } catch (error) {
      this.close();
      throw error;
    }
  }

  get closed() { return Atomics.load(this.signals, Signal.STATE) === BridgeState.CLOSED; }
  get connected() { return Atomics.load(this.signals, Signal.STATE) === BridgeState.OPEN; }

  clientSignal() { return Atomics.load(this.signals, Signal.CLIENT); }

  bindGuestTransport({ memory, commands, events, capacity, work, client, state }) {
    const buffer = memory.buffer;
    const binding = this.#guest = {
      work: new Int32Array(buffer, work, 1),
      client: new Int32Array(buffer, client, 1),
      state: new Int32Array(buffer, state, 1),
    };
    Atomics.store(binding.state, 0, Atomics.load(this.signals, Signal.STATE));
    this.worker.postMessage({ guest: { memory, commands, events, capacity, work, client, state } });
  }

  setGuestPoolActive(owner, active) {
    const hadPool = this.#guestPools.size > 0;
    if (active) this.#guestPools.add(owner);
    else this.#guestPools.delete(owner);
    const guestPoolActive = this.#guestPools.size > 0;
    if (this.#guest && !this.closed && hadPool !== guestPoolActive) this.worker.postMessage({ guestPoolActive });
  }

  bindNativeClientSignal(memory, address) {
    if (!(memory.buffer instanceof SharedArrayBuffer)) return false;
    if (this.#nativeClientSignal) return true;
    this.worker.postMessage({ nativeClientSignal: { memory, address } });
    this.#nativeClientSignal = new Int32Array(memory.buffer, address, 1);
    return true;
  }

  waitForClientSignal(observed, timeout) {
    Atomics.wait(this.signals, Signal.CLIENT, observed, timeout);
  }

  waitForClientSignalAsync(observed, timeout, foreground, index, foregroundObserved) {
    if (!foreground) return Atomics.waitAsync(this.signals, Signal.CLIENT, observed, timeout).value;
    if (this.clientSignal() !== observed) return 'not-equal';
    const handoff = Atomics.waitAsync(foreground, index, foregroundObserved, timeout);
    if (!handoff.async) return handoff.value;
    const network = Atomics.waitAsync(this.signals, Signal.CLIENT, observed, timeout);
    return network.async ? Promise.race([network.value, handoff.value]) : network.value;
  }

  async ready(timeout = Infinity) {
    // Proxy startup shares the browser with APK staging and Wasm compilation.
    // A timed observer can return while the transport continues connecting.
    const deadline = performance.now() + timeout;
    for (;;) {
      const observed = this.clientSignal();
      const state = Atomics.load(this.signals, Signal.STATE);
      if (state !== BridgeState.STARTING) return state === BridgeState.OPEN;
      const remaining = deadline - performance.now();
      if (remaining <= 0) return false;
      await Atomics.waitAsync(this.signals, Signal.CLIENT, observed, remaining).value;
    }
  }

  #id() {
    do { this.#nextId = (this.#nextId + 1) % guestIdBit; }
    while (!this.#nextId || this.sockets.has(this.#nextId) || this.#dns.has(this.#nextId));
    return this.#nextId;
  }

  pump() {
    let moved = false;
    for (let bytes; (bytes = this.incoming.read());) {
      moved = true;
      const { id, type, body } = readFrame(bytes);
      const request = this.#dns.get(id);
      if (request && type === Net.DNS_RESULT) request.body = body;
      else if (request && type === Net.ERROR && body.length === 4) request.error = readUint(body) || Errno.EIO;
      else this.sockets.get(id)?.event(type, body);
    }
    if (moved) wake(this.signals, Signal.WORKER);
    this.#publishControls();
    this.#publishWriteSpace();
    if (this.closed) {
      for (const socket of this.sockets.values()) if (socket.remote) socket.fail(Errno.ENETDOWN);
    }
  }

  bind(socket, host, port) {
    const available = candidate => !this.#bindings.has(candidate);
    if (!port) {
      for (let attempts = 0; attempts < 16384; ++attempts) {
        const candidate = this.#ephemeral;
        this.#ephemeral = candidate === 65535 ? 49152 : candidate + 1;
        if (available(candidate)) { port = candidate; break; }
      }
      if (!port) return -Errno.EADDRNOTAVAIL;
    }
    if (!available(port)) return -Errno.EADDRINUSE;
    socket.local = { host, port };
    this.#bindings.set(port, socket);
    return 0;
  }

  connectLocal(client, host, port) {
    const address = loopbackAddress(host);
    if (!address) return undefined;
    const listener = this.#bindings.get(port);
    if (!listener) return undefined;
    if (!listener.accepts(address, port)) return -Errno.ECONNREFUSED;
    const peer = new StreamSocket(this, this.#id(), listener.family);
    const endpoint = (family, address, port) => ({
      host: family === 10 && !address.includes(':') ? `::ffff:${address}` : address, port,
    });
    const local = loopbackAddress(client.local.host);
    const wildcard = client.local.host === '::' || client.local.host === '0.0.0.0';
    const source = wildcard ? (address.includes(':') ? '::1' : '127.0.0.1') : local;
    if (!client.local.port) {
      const status = this.bind(client, endpoint(client.family, source, 0).host, 0);
      if (status < 0) return status;
    } else client.local = endpoint(client.family, source, client.local.port);
    peer.local = endpoint(peer.family, address, port);
    if (!listener.enqueue(peer)) return -Errno.ECONNREFUSED;
    this.sockets.set(peer.id, peer);
    client.pairWith(peer);
    peer.pairWith(client);
    client.peer = endpoint(client.family, address, port);
    peer.peer = endpoint(peer.family, source, client.local.port);
    return 0;
  }

  release(socket) {
    if (this.#bindings.get(socket.local.port) === socket) this.#bindings.delete(socket.local.port);
    this.#writers.delete(socket);
    this.sockets.delete(socket.id);
  }

  #publishControls() {
    let sent = 0;
    while (sent < this.#controls.length && this.outgoing.write(this.#controls[sent])) ++sent;
    if (sent) {
      this.#controls.splice(0, sent);
      wake(this.signals, Signal.WORKER);
    }
  }

  async #flushControls() {
    this.#flushing = true;
    try {
      while (this.#controls.length && !this.closed) {
        const observed = Atomics.load(this.signals, Signal.CLIENT);
        this.#publishControls();
        if (this.#controls.length) await Atomics.waitAsync(this.signals, Signal.CLIENT, observed).value;
      }
    } finally {
      this.#flushing = false;
    }
  }

  command(type, id, body) {
    if (this.closed) return false;
    const frame = netFrame(type, id, body);
    if (!this.#controls.length && this.outgoing.write(frame)) wake(this.signals, Signal.WORKER);
    else {
      this.#controls.push(frame);
      if (!this.#flushing) void this.#flushControls();
    }
    this.#publishWriteSpace();
    return true;
  }

  sendSpace() {
    return this.#controls.length ? 0 : this.outgoing.available() - 5;
  }

  writeData(id, bytes, type = Net.TCP_SEND) {
    if (this.closed || this.#controls.length || !this.outgoing.write(netFrame(type, id, bytes))) return false;
    wake(this.signals, Signal.WORKER);
    this.#publishWriteSpace();
    return true;
  }

  wait(check, timeout, timeoutResult = -Errno.EAGAIN) {
    const deadline = timeout === Infinity ? Infinity : performance.now() + timeout;
    while (true) {
      const observed = this.clientSignal();
      this.pump();
      const result = check();
      if (result !== undefined) return result;
      if (this.closed) return -Errno.ENETDOWN;
      const remaining = deadline - performance.now();
      if (remaining <= 0) return timeoutResult;
      this.waitForClientSignal(observed, remaining);
    }
  }

  startResolve(host, port, family) {
    const target = targetBody(host, port, family);
    if (!readTarget(target)) return -Errno.ENOENT;
    const id = this.#id();
    this.#dns.set(id, {});
    if (this.command(Net.DNS_RESOLVE, id, target)) return id;
    this.#dns.delete(id);
    return this.closed ? -Errno.ENETDOWN : -Errno.EAGAIN;
  }

  resolveReady(id) {
    this.pump();
    const request = this.#dns.get(id);
    return !request || !!request.error || !!request.body || this.closed;
  }

  readResolve(id, output) {
    const request = this.#dns.get(id);
    if (!request) return -Errno.ENOENT;
    if (request.error) return -request.error;
    if (!request.body) return this.closed ? -Errno.ENETDOWN : undefined;
    if (request.body.length > output.length) return -Errno.ENOBUFS;
    output.set(request.body);
    return request.body.length;
  }

  finishResolve(id) { this.#dns.delete(id); }

  waitResolve(id, output, timeout) {
    return this.wait(() => this.readResolve(id, output), timeout);
  }

  resolve(host, port, family, output) {
    const id = this.startResolve(host, port, family);
    if (id < 0) return id;
    try {
      return this.waitResolve(id, output, dnsTimeout);
    } finally {
      this.finishResolve(id);
    }
  }

  attach(stream, family, abi, listener, type = 1) {
    let socket;
    if (listener) {
      socket = listener.accept();
      if (typeof socket === 'number') return socket;
    } else {
      if (type === 2 && family !== 2 && family !== 10) return -Errno.EAFNOSUPPORT;
      socket = type === 2 ? new DatagramSocket(this, this.#id(), family) : new StreamSocket(this, this.#id(), family);
      this.sockets.set(socket.id, socket);
    }
    stream.waNetSocket = socket;
    const nonblocking = file => Boolean(file.flags & abi.nonblocking);
    const checked = result => {
      if (result < 0) throw abi.error(-result);
      return result;
    };
    // POSIX syscalls use the Emscripten stream, and libkern subscribes directly
    // to readiness changes. The poll hook is also used by standalone clients.
    stream.stream_ops = {
      ...stream.stream_ops,
      poll: () => socket.poll(),
      dup: () => { ++socket.references; },
      close: () => socket.close(),
      read: (file, buffer, offset, length) => checked(socket.receive(buffer.subarray(offset, offset + length), 0,
        nonblocking(file), true)),
      write: (file, buffer, offset, length) => checked(socket.send(buffer.subarray(offset, offset + length), 0,
        nonblocking(file), true)),
      ioctl(file, request, pointer) {
        const heap = abi.words();
        if (request === abi.fionread) heap[pointer >>> 2] = socket.bytesAvailable();
        else if (request === abi.fionbio) {
          file.flags = (file.flags & ~abi.nonblocking) | (heap[pointer >>> 2] ? abi.nonblocking : 0);
        } else throw abi.error(Errno.EINVAL);
        return 0;
      },
    };
    return 0;
  }

  close() {
    if (this.#terminated) return;
    this.#terminated = true;
    this.#controls.length = 0;
    if (this.#guest) {
      Atomics.store(this.#guest.state, 0, BridgeState.CLOSED);
      wake(this.#guest.work, 0);
      wake(this.#guest.client, 0);
    }
    closeNetworkTransport(this.signals, this.#nativeClientSignal);
    this.worker.terminate();
  }
}

export function createNetBridge({ url, worker } = {}) {
  const endpoint = new URL(url ?? '/ws-net', globalThis.location?.href);
  if (endpoint.protocol === 'http:') endpoint.protocol = 'ws:';
  if (endpoint.protocol === 'https:') endpoint.protocol = 'wss:';
  const transport = worker ?? new Worker(new URL('./net_bridge_worker.mjs', import.meta.url), { type: 'module' });
  return new NetBridge(endpoint.href, transport);
}
