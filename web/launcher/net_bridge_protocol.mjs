export const Net = Object.freeze({
  DNS_RESOLVE: 1, TCP_CONNECT: 2, TCP_SEND: 3, TCP_CLOSE: 4, TCP_SHUTDOWN: 5,
  TCP_CREDIT: 6, TCP_OPTION: 7,
  CONNECTED: 0x81, DATA: 0x82, EOF: 0x83, ERROR: 0x84, DNS_RESULT: 0x85, WRITTEN: 0x86,
});

// Error values on the wire are Linux/Bionic errno, independent of the proxy host.
export const Errno = Object.freeze({
  ENOENT: 2, EIO: 5, EAGAIN: 11, EACCES: 13, EMFILE: 24, EPIPE: 32, EINVAL: 22,
  ENOPROTOOPT: 92, EOPNOTSUPP: 95, EAFNOSUPPORT: 97, EADDRINUSE: 98, EADDRNOTAVAIL: 99,
  ENETDOWN: 100, ENETUNREACH: 101, ECONNABORTED: 103, ECONNRESET: 104, ENOBUFS: 105,
  EISCONN: 106, ENOTCONN: 107, ETIMEDOUT: 110, ECONNREFUSED: 111, EHOSTUNREACH: 113,
  EALREADY: 114, EINPROGRESS: 115,
});

export const maxDataBytes = 64 * 1024;
export const maxFrameBytes = maxDataBytes + 5;
// Keep several TLS records in flight across browser worker turns.
export const windowBytes = 512 * 1024;
export const frameOverhead = 256;
export const maxDnsAddresses = 32;
// The high half of the connection ID space belongs to guest descriptors in Wasm.
export const guestIdBit = 0x80000000;

const encoder = new TextEncoder();
const decoder = new TextDecoder();

const view = bytes => new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
export const wireText = bytes => decoder.decode(bytes);
export const wireBytes = text => encoder.encode(text);

// Message header is one opcode and a little-endian uint32 connection/request ID.
export function netFrame(type, id, body = new Uint8Array(0)) {
  const frame = new Uint8Array(5 + body.byteLength);
  frame[0] = type;
  view(frame).setUint32(1, id, true);
  frame.set(body, 5);
  return frame;
}

export function readFrame(bytes) {
  if (bytes.byteLength < 5 || bytes.byteLength > maxFrameBytes) return null;
  const id = view(bytes).getUint32(1, true);
  return id ? { type: bytes[0], id, body: bytes.subarray(5) } : null;
}

export function uintBody(number) {
  const bytes = new Uint8Array(4);
  view(bytes).setUint32(0, number, true);
  return bytes;
}

export const readUint = (bytes, offset = 0) => view(bytes).getUint32(offset, true);

// Targets hold a port, DNS family selector (0/4/6), then the ASCII host or IP.
export function targetBody(host, port, family = 0) {
  const name = wireBytes(host);
  const bytes = new Uint8Array(3 + name.byteLength);
  view(bytes).setUint16(0, port, true);
  bytes[2] = family;
  bytes.set(name, 3);
  return bytes;
}

export function readTarget(bytes) {
  if (bytes.byteLength < 4 || bytes.byteLength > 256) return null;
  const family = bytes[2];
  const host = wireText(bytes.subarray(3));
  if (![0, 4, 6].includes(family) || !/^[a-z0-9_.:%-]+$/i.test(host)) return null;
  return { host, port: view(bytes).getUint16(0, true), family };
}

export function endpointBody(local, peer) {
  const first = targetBody(local.address, local.port);
  const second = targetBody(peer.address, peer.port);
  const bytes = new Uint8Array(1 + first.byteLength + second.byteLength);
  bytes[0] = first.byteLength;
  bytes.set(first, 1);
  bytes.set(second, 1 + first.byteLength);
  return bytes;
}

export function readEndpoints(bytes) {
  const end = 1 + bytes[0];
  const local = readTarget(bytes.subarray(1, end));
  const peer = readTarget(bytes.subarray(end));
  return local && peer ? { local, peer } : null;
}

export const BridgeState = Object.freeze({ STARTING: 0, OPEN: 1, CLOSED: 2 });
export const Signal = Object.freeze({ CLIENT: 0, WORKER: 1, STATE: 2, FOREGROUND: 3 });
export const signalCount = Object.keys(Signal).length;

export function wake(signals, index, count = Infinity) {
  Atomics.add(signals, index, 1);
  Atomics.notify(signals, index, count);
}

// Publish the Wasm observer before notifying the launcher to run the guest.
export function wakeClient(signals, nativeSignal, foreground = true) {
  if (nativeSignal) wake(nativeSignal, 0);
  wake(signals, Signal.CLIENT);
  if (foreground) wake(signals, Signal.FOREGROUND);
}

export function closeNetworkTransport(signals, nativeSignal) {
  if (Atomics.exchange(signals, Signal.STATE, BridgeState.CLOSED) === BridgeState.CLOSED) return;
  wake(signals, Signal.WORKER);
  wakeClient(signals, nativeSignal);
}

// One producer and one consumer per ring. Guest callers take a Wasm mutex
// before accessing their end of a ring. Publishing an index commits the frame.
export class FrameRing {
  static allocate(capacity = 1024 * 1024) {
    return new SharedArrayBuffer(8 + capacity);
  }

  constructor(buffer, offset = 0, capacity = buffer.byteLength - offset - 8) {
    this.indices = new Int32Array(buffer, offset, 2);
    this.bytes = new Uint8Array(buffer, offset + 8, capacity);
    this.mask = this.bytes.byteLength - 1;
    if (this.bytes.byteLength < maxFrameBytes + 4 || (this.bytes.byteLength & this.mask))
      throw new RangeError('Invalid network ring capacity');
  }

  available() {
    const read = Atomics.load(this.indices, 0);
    const write = Atomics.load(this.indices, 1);
    return this.bytes.byteLength - ((write - read) >>> 0) - 4;
  }

  write(frame) {
    if (frame.byteLength > this.available()) return false;
    const at = Atomics.load(this.indices, 1);
    const length = frame.byteLength;
    for (let i = 0; i < 4; ++i) this.bytes[(at + i) & this.mask] = length >>> (8 * i);
    const offset = (at + 4) & this.mask;
    const first = Math.min(length, this.bytes.byteLength - offset);
    this.bytes.set(frame.subarray(0, first), offset);
    if (first < length) this.bytes.set(frame.subarray(first), 0);
    Atomics.store(this.indices, 1, at + 4 + length);
    return true;
  }

  read() {
    const at = Atomics.load(this.indices, 0);
    if (at === Atomics.load(this.indices, 1)) return undefined;
    let length = 0;
    for (let i = 0; i < 4; ++i) length |= this.bytes[(at + i) & this.mask] << (8 * i);
    if (length < 5 || length > maxFrameBytes) throw new RangeError('Invalid network ring frame');
    const frame = new Uint8Array(length);
    const offset = (at + 4) & this.mask;
    const first = Math.min(length, this.bytes.byteLength - offset);
    frame.set(this.bytes.subarray(offset, offset + first));
    if (first < length) frame.set(this.bytes.subarray(0, length - first), first);
    Atomics.store(this.indices, 0, at + 4 + length);
    return frame;
  }
}
