import { AppDataCache } from './app_data.mjs';
import { douyinPackageName, isDouyinRateSettingsPath,
  parseDouyinRateSettings, usesHardwareDecoder } from './douyin_rate_settings.mjs';
import { WorkerClient } from '../workers/worker_rpc.mjs';

export const CACHE_SCHEMA_VERSION = 1;
export const JIT_FORMAT_VERSION = 3;
export const JAVA_JIT_FORMAT_VERSION = 2;

const sampleBytes = 4096;
const encoder = new TextEncoder();
const miB = 1024 * 1024;
const jitDatabase = 'wa-boot-cache-v1';
const jitStore = 'jit';
const jitMagic = 0x54494a57; // WJIT
const jitHeaderBytes = 16;
const jitEntryBytes = 20;
const jitSlotBytes = 24;
const jitDirectory = 'wa-jit-cache-v1';
const javaJitDirectory = 'wa-java-jit-cache-v1';
const jitReaderName = 'wa-jit-cache-reader';
const indexedJitMagic = 0x49494a57; // WJII
const javaJitMagic = 0x414a4a57; // WJJA
const jitFilePattern = /^[0-9a-f]{64}\.jit$/;
const jitFileKeyOffset = 20;
const jitFileContextOffset = jitFileKeyOffset + 64;
const jitFileContextBytes = 32;
const jitFileChecksumOffset = jitFileContextOffset + jitFileContextBytes;
const jitFileHeaderBytes = jitFileChecksumOffset + 8;
const maxJitFileBytes = 0xffffffff;
const decoder = new TextDecoder('utf-8', { fatal: true });
const dexDirectory = 'wa-dex-cache-v1';
const maxDexBundleBytes = 0xffffffff; // WDEX stores length and offsets as uint32.
const dexMagic = 0x58454457; // WDEX
const dexHeaderBytes = 88;
const dexKeyOffset = 16;
const dexUseOffset = 80;
const dexEntryBytes = 12;
const dexWriteBytes = 2 * miB;
const dexClassDirectory = 'wa-dex-classes-v1';
const jitReaderTimeoutMs = 1000;

async function sha256(bytes) {
  const digest = await globalThis.crypto.subtle.digest('SHA-256', bytes);
  return Array.from(new Uint8Array(digest), byte => byte.toString(16).padStart(2, '0')).join('');
}

export async function deriveApkKey(packageName, source) {
  const inMemory = source instanceof Uint8Array;
  const size = inMemory ? source.byteLength : source.size;
  if (!Number.isSafeInteger(size) || size <= 0) throw new TypeError('Invalid APK size');
  const metadata = encoder.encode(JSON.stringify([CACHE_SCHEMA_VERSION, packageName, size]));
  const sample = new Uint8Array(metadata.byteLength + Math.min(size, 3 * sampleBytes));
  sample.set(metadata);
  const offsets = size <= 3 * sampleBytes ? [0] : [0, Math.floor((size - sampleBytes) / 2), size - sampleBytes];
  await Promise.all(offsets.map(async (offset, index) => {
    const start = metadata.byteLength + index * sampleBytes;
    const target = sample.subarray(start, offsets.length === 1 ? undefined : start + sampleBytes);
    if (inMemory) target.set(source.subarray(offset, offset + target.byteLength));
    else if (source instanceof Blob) target.set(new Uint8Array(await source.slice(offset, offset + target.byteLength).arrayBuffer()));
    else if (source.read(target, offset) !== target.byteLength) throw new Error('Short APK sample read');
  }));
  return sha256(sample);
}

function jitKey(pc, hash) {
  // Native Wasm units contain absolute guest addresses, including fault and resume PCs.
  return (pc << 64n) | hash;
}

function packJitChunk(entries, size, abi) {
  const buffer = new ArrayBuffer(size);
  const bytes = new Uint8Array(buffer);
  const view = new DataView(buffer);
  view.setUint32(0, jitMagic, true);
  view.setUint32(4, JIT_FORMAT_VERSION, true);
  view.setBigUint64(8, abi, true);
  let offset = jitHeaderBytes;
  for (const [key, wasm] of entries) {
    view.setBigUint64(offset, key >> 64n, true);
    view.setBigUint64(offset + 8, key, true);
    view.setUint32(offset + 16, wasm.byteLength, true);
    offset += jitEntryBytes;
    bytes.set(wasm, offset);
    offset += wasm.byteLength;
  }
  return buffer;
}

function inspectJitChunk(buffer, abi) {
  if (!(buffer instanceof ArrayBuffer || (typeof SharedArrayBuffer === 'function' && buffer instanceof SharedArrayBuffer)) ||
      buffer.byteLength < jitHeaderBytes)
    return null;
  const view = new DataView(buffer);
  if (view.getUint32(0, true) !== jitMagic || view.getUint32(4, true) !== JIT_FORMAT_VERSION ||
      view.getBigUint64(8, true) !== abi) return null;
  let count = 0;
  for (let offset = jitHeaderBytes; offset < buffer.byteLength;) {
    if (buffer.byteLength - offset < jitEntryBytes) return null;
    const length = view.getUint32(offset + 16, true);
    offset += jitEntryBytes;
    if (length < 8 || length > buffer.byteLength - offset ||
        view.getUint32(offset, true) !== 0x6d736100 || view.getUint32(offset + 4, true) !== 1) return null;
    ++count;
    offset += length;
  }
  return { view, count };
}

function unpackJitChunk(buffer, abi) {
  const chunk = inspectJitChunk(buffer, abi);
  if (!chunk) return null;
  const { view } = chunk;
  const entries = new Map();
  for (let offset = jitHeaderBytes; offset < buffer.byteLength;) {
    const key = jitKey(view.getBigUint64(offset, true), view.getBigUint64(offset + 8, true));
    const length = view.getUint32(offset + 16, true);
    offset += jitEntryBytes;
    if (entries.has(key)) return null;
    entries.set(key, new Uint8Array(buffer, offset, length));
    offset += length;
  }
  return entries;
}

function probeJitIndex(keys, ranges, mask, pc, hash) {
  // Shared with LookupCachedJitUnit in wasm_jit.cpp. A zero length marks an empty slot.
  const mixed = hash ^ (hash >> 32n) ^ (pc >> 2n) ^ (pc >> 34n);
  let slot = Number(BigInt.asUintN(32, mixed)) & mask;
  while (ranges[slot * 6 + 5] && (keys[slot * 3] !== pc || keys[slot * 3 + 1] !== hash))
    slot = (slot + 1) & mask;
  return slot;
}

function jitCapacity(count) {
  let capacity = 1;
  while (capacity * 2 < count * 3) capacity *= 2;
  return capacity;
}

function jitIndex(tableBuffer, bytesBuffer, loaded) {
  return { keys: new BigUint64Array(tableBuffer), ranges: new Uint32Array(tableBuffer),
    bytesBuffer, mask: tableBuffer.byteLength / jitSlotBytes - 1, loaded,
    shared: typeof SharedArrayBuffer === 'function' && tableBuffer instanceof SharedArrayBuffer &&
      bytesBuffer instanceof SharedArrayBuffer };
}

function addJitSlot(index, pc, hash, offset, length) {
  const { keys, ranges, mask } = index;
  const slot = probeJitIndex(keys, ranges, mask, pc, hash);
  if (ranges[slot * 6 + 5]) return false;
  keys[slot * 3] = pc;
  keys[slot * 3 + 1] = hash;
  ranges[slot * 6 + 4] = offset;
  ranges[slot * 6 + 5] = length;
  return true;
}

function indexJitChunk(buffer, abi, share, local) {
  const chunk = inspectJitChunk(buffer, abi);
  if (!chunk || buffer.byteLength > maxJitFileBytes) return;
  const { view, count } = chunk;
  const capacity = jitCapacity(count);
  let tableBuffer, bytesBuffer = buffer;
  if (share) {
    try {
      const table = new SharedArrayBuffer(capacity * jitSlotBytes);
      if (buffer instanceof ArrayBuffer) {
        const bytes = new SharedArrayBuffer(buffer.byteLength);
        new Uint8Array(bytes).set(new Uint8Array(buffer));
        bytesBuffer = bytes;
      }
      tableBuffer = table;
    } catch { /* Keep the foreground index if shared storage is unavailable. */ }
  }
  tableBuffer ??= new ArrayBuffer(capacity * jitSlotBytes);
  const index = jitIndex(tableBuffer, bytesBuffer, count);
  for (let offset = jitHeaderBytes; offset < buffer.byteLength;) {
    const pc = view.getBigUint64(offset, true), hash = view.getBigUint64(offset + 8, true);
    const length = view.getUint32(offset + 16, true);
    offset += jitEntryBytes;
    if (!addJitSlot(index, pc, hash, offset, length)) return;
    if (local.size && local.has(jitKey(pc, hash))) --index.loaded;
    offset += length;
  }
  return index;
}

function packIndexedJit(entries) {
  const count = entries.size;
  if (!count) return;
  const indexBytes = jitCapacity(count) * jitSlotBytes;
  let payloadBytes = 0;
  for (const bytes of entries.values()) payloadBytes += bytes.byteLength;
  if (jitFileHeaderBytes + indexBytes + payloadBytes > maxJitFileBytes) throw new RangeError('Native JIT cache is too large');
  const table = new Uint8Array(indexBytes);
  const payload = new Uint8Array(payloadBytes);
  const index = jitIndex(table.buffer, payload.buffer, count);
  let offset = 0;
  for (const [key, bytes] of entries) {
    addJitSlot(index, key >> 64n, BigInt.asUintN(64, key), offset, bytes.length);
    payload.set(bytes, offset);
    offset += bytes.length;
  }
  return { table, payload, count };
}

function jitIndexEntries(index) {
  const entries = new Map();
  if (index) {
    const { keys, ranges, bytesBuffer, mask } = index;
    for (let slot = 0; slot <= mask; ++slot) {
      const length = ranges[slot * 6 + 5];
      if (length) entries.set(jitKey(keys[slot * 3], keys[slot * 3 + 1]),
        new Uint8Array(bytesBuffer, ranges[slot * 6 + 4], length));
    }
  }
  return entries;
}

// Fletcher-64 over little-endian words. Pad the end of each region with zeros.
// Reducing every 1024 words keeps both sums within exact integer precision.
function updateJitChecksum(checksum, bytes) {
  const words = new Uint32Array(bytes.buffer, bytes.byteOffset, Math.floor(bytes.length / 4));
  let [low, high] = checksum;
  const end = words.length - words.length % 4;
  for (let start = 0; start < end; start += 1024) {
    const limit = Math.min(start + 1024, end);
    for (let i = start; i < limit; i += 4) {
      const a = words[i], b = words[i + 1], c = words[i + 2], d = words[i + 3];
      high += 4 * (low + a) + 3 * b + 2 * c + d;
      low += a + b + c + d;
    }
    low %= 0xffffffff;
    high %= 0xffffffff;
  }
  for (let i = end; i < words.length; ++i) {
    low += words[i];
    high += low;
  }
  const tail = words.length * 4;
  if (tail < bytes.length) {
    for (let i = tail; i < bytes.length; ++i) low += bytes[i] << (8 * (i - tail));
    high += low;
  }
  checksum[0] = low % 0xffffffff;
  checksum[1] = high % 0xffffffff;
}

function jitFileChecksum(header, table, payload) {
  const checksum = [0, 0];
  updateJitChecksum(checksum, header.subarray(0, jitFileChecksumOffset));
  updateJitChecksum(checksum, table);
  updateJitChecksum(checksum, payload);
  return checksum;
}

class JitFile {
  #location;

  constructor(storage, locks, directory, key, magic, version, readOnWorker) {
    this.locks = locks;
    this.directory = directory;
    this.magic = magic;
    this.version = version;
    this.readOnWorker = readOnWorker;
    this.#location = Promise.all([Promise.resolve().then(() => storage.getDirectory()), key]).catch(() => []);
  }

  static #read(access, key, { magic, version }, shared, context) {
    const size = access.getSize();
    if (size < jitFileHeaderBytes || size > maxJitFileBytes) return;
    const header = new Uint8Array(jitFileHeaderBytes);
    if (access.read(header, { at: 0 }) !== header.length) return;
    const view = new DataView(header.buffer);
    const indexBytes = view.getUint32(8, true), payloadBytes = view.getUint32(12, true);
    const count = view.getUint32(16, true);
    const storedContext = header.subarray(jitFileContextOffset, jitFileChecksumOffset);
    if (view.getUint32(0, true) !== magic || view.getUint32(4, true) !== version ||
        !encoder.encode(key).every((byte, i) => byte === header[jitFileKeyOffset + i]) ||
        (context && !context.every((byte, i) => byte === storedContext[i])) ||
        size !== jitFileHeaderBytes + indexBytes + payloadBytes || !count || count > payloadBytes) return;
    if (magic === indexedJitMagic && (indexBytes !== jitCapacity(count) * jitSlotBytes || count * 8 > payloadBytes))
      return;
    if (magic === javaJitMagic && count * 8 > indexBytes) return;
    const allocate = size => {
      if (shared) {
        try { return new Uint8Array(new SharedArrayBuffer(size)); }
        catch { /* Retain the foreground cache when shared memory is unavailable. */ }
      }
      return new Uint8Array(size);
    };
    const table = allocate(indexBytes), payload = allocate(payloadBytes);
    if (access.read(table, { at: jitFileHeaderBytes }) !== indexBytes ||
        access.read(payload, { at: jitFileHeaderBytes + indexBytes }) !== payloadBytes) return;
    return { table, payload, count, header, context: storedContext };
  }

  static #verified(record) {
    if (!record) return;
    const view = new DataView(record.header.buffer);
    const [low, high] = jitFileChecksum(record.header, record.table, record.payload);
    if (low === view.getUint32(jitFileChecksumOffset, true) && high === view.getUint32(jitFileChecksumOffset + 4, true))
      return record;
  }

  async load(shared, closed, context) {
    try {
      const [root, key] = await this.#location;
      if (!root || !jitFilePattern.test(`${key}.jit`) || closed()) return;
      const directory = await root.getDirectoryHandle(this.directory);
      const file = await directory.getFileHandle(`${key}.jit`);
      if (closed()) return;
      if (this.readOnWorker) {
        try {
          return await this.readOnWorker({ file, key, magic: this.magic, version: this.version,
            shared: !!shared, context: context?.() });
        } catch {
          // Older browsers may be unable to clone an OPFS handle.
          if (closed()) return;
        }
      }
      return await JitFile.readFile(file, key, this, shared, context?.(), closed);
    } catch { /* Fall back to IndexedDB when a committed OPFS record is unavailable. */ }
  }

  static async readFile(file, key, format, shared, context, closed) {
    let record;
    try {
      const access = await file.createSyncAccessHandle({ mode: 'read-only' });
      try {
        if (!closed()) record = JitFile.#read(access, key, format, shared, context);
      } finally {
        access.close();
      }
    } catch { /* Fall back to IndexedDB when a committed OPFS record is unavailable. */ }
    return JitFile.#verified(record);
  }

  #write(access, key, context, { table, payload, count }) {
    const header = new Uint8Array(jitFileHeaderBytes);
    const view = new DataView(header.buffer);
    view.setUint32(0, this.magic, true);
    view.setUint32(4, this.version, true);
    view.setUint32(8, table.length, true);
    view.setUint32(12, payload.length, true);
    view.setUint32(16, count, true);
    header.set(encoder.encode(key), jitFileKeyOffset);
    header.set(context, jitFileContextOffset);
    const [low, high] = jitFileChecksum(header, table, payload);
    view.setUint32(jitFileChecksumOffset, low, true);
    view.setUint32(jitFileChecksumOffset + 4, high, true);
    const write = (bytes, at) => {
      if (access.write(bytes, { at }) !== bytes.length) throw new Error('Short JIT cache write');
    };
    // Truncation clears the previous commit marker. Publish the new header
    // after the body is durable so readers can reject an interrupted update.
    access.truncate(0);
    write(table, jitFileHeaderBytes);
    write(payload, jitFileHeaderBytes + table.length);
    access.flush();
    write(header, 0);
    access.flush();
  }

  async save(context, closed, update) {
    const [root, key] = await this.#location;
    if (!root || !jitFilePattern.test(`${key}.jit`) || closed()) return false;
    const name = `${key}.jit`;
    const save = async () => {
      const directory = await root.getDirectoryHandle(this.directory, { create: true });
      let replacement;
      await saveCacheFile(directory, name, closed, async () => {
        const file = await directory.getFileHandle(name, { create: true });
        const access = await file.createSyncAccessHandle();
        try {
          if (closed()) return;
          replacement ??= update(JitFile.#verified(JitFile.#read(access, key, this, false, context)));
          if (replacement) this.#write(access, key, context, replacement);
        } finally {
          access.close();
        }
      }, jitFilePattern);
      return !closed();
    };
    // Serialize merges across tabs. The sync handle itself is held only
    // during synchronous I/O, and closed before any quota eviction.
    return this.locks
      ? this.locks.request(`${this.directory}:${name}`, { signal: AbortSignal.timeout(1000) }, save)
      : save();
  }
}

function openJitDatabase(indexedDB) {
  return new Promise((resolve, reject) => {
    const request = indexedDB.open(jitDatabase, CACHE_SCHEMA_VERSION);
    let blocked = false;
    request.onblocked = () => {
      blocked = true;
      resolve(null);
    };
    request.onupgradeneeded = () => {
      if (!request.result.objectStoreNames.contains(jitStore)) request.result.createObjectStore(jitStore);
    };
    request.onerror = () => reject(request.error);
    request.onsuccess = () => {
      const db = request.result;
      if (blocked) db.close();
      else {
        db.onversionchange = () => db.close();
        resolve(db);
      }
    };
  });
}

async function accessJitRecord(indexedDB, apkKey, update) {
  if (!indexedDB) return;
  const db = await openJitDatabase(indexedDB);
  if (!db) return;
  try {
    const key = await apkKey;
    if (!key) return;
    return await new Promise((resolve, reject) => {
      const transaction = db.transaction(jitStore, update ? 'readwrite' : 'readonly');
      const store = transaction.objectStore(jitStore);
      let record;
      transaction.oncomplete = () => resolve(record);
      transaction.onabort = () => reject(transaction.error);
      const get = store.get(key);
      get.onsuccess = () => {
        record = get.result;
        if (!update) return;
        try {
          store.put(update(record), key);
        } catch (error) {
          reject(error);
          transaction.abort();
        }
      };
    });
  } finally {
    db.close();
  }
}

async function preloadJitRecord(file, shared, closed, database, key, context) {
  const disk = await file?.load(shared, closed, context);
  const legacy = !disk && !closed() ? await accessJitRecord(database, key) : undefined;
  return { disk, legacy };
}

class JitCache {
  #entries = new Map();
  #pending = new Map();
  #pcObservers = new Set();
  #abi;
  #context;
  #file;
  #migrate = false;
  #record;
  #index;
  #workerLookups;
  #flush;
  #closed = false;

  constructor(indexedDB, storage, locks, apkKey, stats, shareWithWorkers, readOnWorker) {
    this.indexedDB = indexedDB;
    this.apkKey = apkKey;
    this.stats = stats;
    if (shareWithWorkers && typeof SharedArrayBuffer === 'function') {
      this.#workerLookups = new Int32Array(new SharedArrayBuffer(8));
      Object.defineProperties(stats, {
        jitWorkerCacheHits: { enumerable: true, get: () => Atomics.load(this.#workerLookups, 0) },
        jitWorkerCacheMisses: { enumerable: true, get: () => Atomics.load(this.#workerLookups, 1) },
      });
    }
    if (storage) this.#file = new JitFile(storage, locks, jitDirectory, apkKey, indexedJitMagic, JIT_FORMAT_VERSION,
      readOnWorker);
    this.preloaded = preloadJitRecord(this.#file, this.#workerLookups, () => this.#closed,
      indexedDB, apkKey, () => this.#context).then(record => {
      if (!this.#closed) this.#record = record;
    }).catch(() => {});
  }

  hydrate(module) {
    if (this.#closed || this.ready) return this.ready;
    const abi = module._wa_dbt_jit_cache_abi?.();
    if (typeof abi === 'bigint') {
      this.#abi = BigInt.asUintN(64, abi);
      this.#context = new Uint8Array(jitFileContextBytes);
      new DataView(this.#context.buffer).setBigUint64(0, this.#abi, true);
    }
    return this.ready = this.preloaded.then(async () => {
      const record = this.#record;
      this.#record = undefined;
      if (this.#closed || this.#abi === undefined || !record) return;
      const { disk, legacy } = record;
      if (disk && this.#context.every((byte, i) => byte === disk.context[i])) {
        this.#index = jitIndex(disk.table.buffer, disk.payload.buffer, disk.count);
        const { keys, ranges, mask } = this.#index;
        for (const key of this.#entries.keys()) {
          const slot = probeJitIndex(keys, ranges, mask, key >> 64n, BigInt.asUintN(64, key));
          if (ranges[slot * 6 + 5]) --this.#index.loaded;
        }
      } else {
        const fallback = disk ? await accessJitRecord(this.indexedDB, this.apkKey) : legacy;
        if (this.#closed) return;
        this.#index = indexJitChunk(fallback, this.#abi, this.#workerLookups, this.#entries);
        this.#migrate = !!this.#index?.loaded && !!this.#file;
      }
      if (this.#index) {
        this.stats.jitCacheLoaded += this.#index.loaded;
        for (const observe of this.#pcObservers) this.#observeIndex(observe);
      }
    }).catch(() => {});
  }

  #observeIndex(observe) {
    if (!this.#index?.loaded) return;
    const { keys, ranges } = this.#index;
    for (let slot = 0; slot < keys.length / 3; ++slot) {
      if (ranges[slot * 6 + 5]) observe(keys[slot * 3]);
    }
  }

  observePcs(observe) {
    this.#observeIndex(observe);
    for (const key of this.#entries.keys()) observe(key >> 64n);
    this.#pcObservers.add(observe);
    return () => this.#pcObservers.delete(observe);
  }

  get(pc, hash) {
    pc = BigInt.asUintN(64, pc);
    hash = BigInt.asUintN(64, hash);
    let entry = this.#entries.size ? this.#entries.get(jitKey(pc, hash)) : undefined;
    if (!entry && this.#index) {
      const { keys, ranges, bytesBuffer, mask } = this.#index;
      const slot = probeJitIndex(keys, ranges, mask, pc, hash);
      const length = ranges[slot * 6 + 5];
      if (length) entry = new Uint8Array(bytesBuffer, ranges[slot * 6 + 4], length);
    }
    if (entry) ++this.stats.jitCacheHits;
    else ++this.stats.jitCacheMisses;
    return entry;
  }

  put(pc, hash, bytes) {
    if (this.#closed || this.#abi === undefined || !(bytes instanceof Uint8Array) || bytes.byteLength < 8) return;
    pc = BigInt.asUintN(64, pc);
    const key = jitKey(pc, BigInt.asUintN(64, hash));
    const added = !this.#entries.has(key);
    this.#entries.set(key, bytes);
    this.#pending.set(key, bytes);
    if (added) {
      for (const observe of this.#pcObservers) observe(pc);
    }
  }

  connectNativeWorkers(module) {
    if (!this.#workerLookups || this.#abi === undefined) return;
    const cache = this;
    // ConnectWorkers appends each owner port before handing its peer to the worker.
    // Queue the snapshot then, even when the owner stays in synchronous guest boot.
    module.waDbtNativeBuses ??= new class extends Map {
      set(owner, bus) {
        super.set(owner, bus);
        const push = bus.ports.push.bind(bus.ports);
        const active = () => this.get(owner) === bus && !cache.#closed;
        bus.ports.push = port => {
          port.addEventListener('message', ({ data }) => {
            if (!active()) return;
            for (const unit of data) {
              // The bus's onmessage handler has already filtered older generations.
              if (unit.abi === cache.#abi && typeof unit.codeHash === 'bigint' && bus.units.get(unit.pc) === unit)
                cache.put(unit.pc, unit.codeHash, unit.bytes);
            }
          });
          const send = () => {
            if (!active()) return;
            const index = cache.#index?.shared ? cache.#index : undefined;
            try {
              port.postMessage([{
                // Reserved outside the range of guest PCs. The worker checks the normal PC and hash on lookup.
                pc: -1n, generation: 0n, abi: cache.#abi, tableBuffer: index?.keys.buffer, bytesBuffer: index?.bytesBuffer,
                mask: index?.mask ?? 0, lookups: cache.#workerLookups,
              }]);
            } catch { /* Cache sharing is best effort. */ }
          };
          send();
          if (!cache.#index) void cache.ready.then(() => { if (cache.#index?.shared) send(); });
          return push(port);
        };
        return this;
      }
    }();
  }

  flush() {
    if (this.#closed || (!this.#pending.size && !this.#migrate)) return this.#flush;
    if (this.#flush) return this.#flush.then(() => this.flush());
    return this.#flush = this.#save().catch(() => {}).finally(() => { this.#flush = undefined; });
  }

  async #save() {
    await this.ready;
    if (this.#closed) return;
    const pending = this.#pending;
    this.#pending = new Map();
    const merge = entries => {
      for (const [key, bytes] of pending) entries.set(key, bytes);
      return entries;
    };
    if (this.#file) {
      try {
        const saved = await this.#file.save(this.#context, () => this.#closed, old => {
          const entries = jitIndexEntries(old ? jitIndex(old.table.buffer, old.payload.buffer, old.count) : this.#index);
          return packIndexedJit(merge(entries));
        });
        if (saved) {
          this.#migrate = false;
          return;
        }
      } catch { /* The OPFS file may be locked, denied or out of space. */ }
    }
    if (this.#closed || !pending.size) return;
    try {
      // Merge inside the transaction so concurrent launches retain each other's entries.
      await accessJitRecord(this.indexedDB, this.apkKey, record => {
        const entries = merge(unpackJitChunk(record, this.#abi) ?? new Map());
        let size = jitHeaderBytes;
        for (const bytes of entries.values()) size += jitEntryBytes + bytes.byteLength;
        return packJitChunk(entries, size, this.#abi);
      });
    } catch {
      if (!this.#closed) {
        for (const [key, bytes] of this.#pending) pending.set(key, bytes);
        this.#pending = pending;
      }
    }
  }

  close() {
    this.#closed = true;
    this.#pcObservers.clear();
    this.#pending.clear();
    this.#entries.clear();
    this.#record = undefined;
    this.#index = undefined;
  }
}

async function javaApkKey(packageName, apkKey, source) {
  const apk = await (typeof source === 'function' ? source() : source);
  // File-backed launches also key on the ZIP index, including every DEX's CRC and size.
  const identity = typeof apk?.read === 'function' || Number.isSafeInteger(apk?.lastModified)
    ? [await apkKey, await javaZipIndexDigest(apk)]
    : [await sha256(apk instanceof Blob ? await apk.arrayBuffer() : apk)];
  return JSON.stringify(['java-jit', JAVA_JIT_FORMAT_VERSION, packageName, ...identity]);
}

async function javaZipIndexDigest(apk) {
  const read = async (start, end) => {
    if (apk instanceof Blob) return apk.slice(start, end).arrayBuffer();
    const bytes = new Uint8Array(end - start);
    if (apk.read(bytes, start) !== bytes.length) throw new Error('Incomplete APK ZIP index');
    return bytes.buffer;
  };
  const endBytes = 22;
  const locatorBytes = 20;
  const tailStart = Math.max(0, apk.size - endBytes - 0xffff - locatorBytes);
  const tail = new DataView(await read(tailStart, apk.size));
  for (let end = tail.byteLength - endBytes; end >= 0; --end) {
    if (tail.getUint32(end, true) !== 0x06054b50 ||
        tail.getUint16(end + 20, true) !== tail.byteLength - end - endBytes) continue;
    let size = tail.getUint32(end + 12, true), start = tail.getUint32(end + 16, true);
    if (size === 0xffffffff || start === 0xffffffff) {
      const locator = end - locatorBytes;
      if (locator < 0 || tail.getUint32(locator, true) !== 0x07064b50) break;
      const zip64Offset = Number(tail.getBigUint64(locator + 8, true));
      if (!Number.isSafeInteger(zip64Offset) || zip64Offset + 56 > tailStart + locator) break;
      const zip64 = new DataView(await read(zip64Offset, zip64Offset + 56));
      if (zip64.getUint32(0, true) !== 0x06064b50) break;
      size = Number(zip64.getBigUint64(40, true));
      start = Number(zip64.getBigUint64(48, true));
    }
    if (!Number.isSafeInteger(start + size) || start + size > tailStart + end) break;
    return sha256(start >= tailStart ? new Uint8Array(tail.buffer, start - tailStart, size)
      : await read(start, start + size));
  }
  // The method key still covers the DEX when a usable ZIP index is absent.
  return sha256(tail.buffer);
}

function mergeJavaMethods(destination, source) {
  for (const [dex, methods] of source) {
    let target = destination.get(dex);
    if (!(target instanceof Map)) destination.set(dex, target = new Map());
    for (const [method, bytes] of methods) target.set(method, bytes);
  }
}

// Java index: each DEX has a UTF-8 key and a list of (method ID, byte
// length) pairs. Record bodies are consecutive slices of the payload.
function packJavaJit(dexes) {
  let count = 0, indexBytes = 0, payloadBytes = 0;
  const groups = [];
  for (const [dex, methods] of dexes) {
    if (!methods.size) continue;
    const key = encoder.encode(dex);
    groups.push({ key, methods });
    count += methods.size;
    indexBytes += 8 + key.length + 8 * methods.size;
    for (const bytes of methods.values()) payloadBytes += bytes.length;
  }
  if (!count) return;
  if (jitFileHeaderBytes + indexBytes + payloadBytes > maxJitFileBytes) throw new RangeError('Java JIT cache is too large');
  const table = new Uint8Array(indexBytes), payload = new Uint8Array(payloadBytes);
  const view = new DataView(table.buffer);
  let index = 0, offset = 0;
  for (const { key, methods } of groups) {
    view.setUint32(index, key.length, true);
    view.setUint32(index + 4, methods.size, true);
    table.set(key, index + 8);
    index += 8 + key.length;
    for (const [method, bytes] of methods) {
      view.setUint32(index, method, true);
      view.setUint32(index + 4, bytes.length, true);
      payload.set(bytes, offset);
      index += 8;
      offset += bytes.length;
    }
  }
  return { table, payload, count };
}

function unpackJavaJit(record) {
  if (!record) return;
  const { table, payload, count } = record;
  const view = new DataView(table.buffer);
  const dexes = new Map();
  let index = 0, offset = 0, loaded = 0;
  while (index < table.length) {
    if (table.length - index < 8) return;
    const keyBytes = view.getUint32(index, true), methodsCount = view.getUint32(index + 4, true);
    index += 8;
    if (!keyBytes || !methodsCount || methodsCount > count - loaded ||
        keyBytes + methodsCount * 8 > table.length - index) return;
    let dex;
    try { dex = decoder.decode(table.subarray(index, index + keyBytes)); }
    catch { return; }
    if (dexes.has(dex)) return;
    index += keyBytes;
    const methods = new Map();
    for (let methodIndex = 0; methodIndex < methodsCount; ++methodIndex) {
      const method = view.getUint32(index, true), length = view.getUint32(index + 4, true);
      if (!length || length > payload.length - offset || methods.has(method)) return;
      methods.set(method, payload.subarray(offset, offset + length));
      index += 8;
      offset += length;
    }
    loaded += methodsCount;
    dexes.set(dex, methods);
  }
  if (loaded === count && offset === payload.length) return dexes;
}

class JavaJitCache {
  #entries = new Map();
  #pending = new Map();
  #context;
  #file;
  #record;
  #migrate = false;
  #flush;
  #closed = false;

  constructor(database, storage, locks, key, { abi, classpath = [] }, stats, readOnWorker) {
    this.database = database;
    this.key = key;
    this.stats = stats;
    this.context = () => this.#context ??= Promise.resolve().then(() => Promise.all([
      typeof abi === 'function' ? abi() : abi, ...classpath.map(sha256),
    ])).then(async ([runtime, ...dex]) => {
      if (!runtime) return;
      const identity = JSON.stringify([runtime, ...dex]);
      const digest = this.#file && new Uint8Array(await globalThis.crypto.subtle.digest('SHA-256', encoder.encode(identity)));
      return { identity, digest };
    }).catch(() => null);
    if (storage) {
      const fileKey = Promise.resolve(key).then(identity => identity && sha256(encoder.encode(identity)));
      const read = readOnWorker && (args => {
        // Hash the classpath while the worker reads the warm method records.
        void this.context();
        return readOnWorker(args);
      });
      this.#file = new JitFile(storage, locks, javaJitDirectory, fileKey, javaJitMagic, JAVA_JIT_FORMAT_VERSION,
        read);
    }
    this.preloaded = preloadJitRecord(this.#file, false, () => this.#closed, database, key).then(record => {
      if (!this.#closed) this.#record = record;
    }).catch(() => {});
    this.ready = this.preloaded.then(() => this.#load()).catch(() => {});
  }

  async #load() {
    if (!this.#record) return;
    const { disk, legacy } = this.#record;
    this.#record = undefined;
    if (disk) {
      const context = await this.context();
      if (this.#closed || !context) return;
      if (context.digest.every((byte, i) => byte === disk.context[i])) {
        const dexes = unpackJavaJit(disk);
        if (dexes) {
          this.#entries = dexes;
          this.stats.javaTier1CacheLoaded = disk.count;
          return;
        }
      }
    }
    const record = disk ? await accessJitRecord(this.database, this.key) : legacy;
    if (this.#closed || record?.version !== JAVA_JIT_FORMAT_VERSION || !(record.dexes instanceof Map)) return;
    const context = await this.context();
    if (this.#closed || !context || record.context !== context.identity) return;
    // IndexedDB restores the method maps. Inspect a method's binary record
    // only when the compiler requests it.
    this.#entries = record.dexes;
    this.stats.javaTier1CacheLoaded = [...this.#entries.values()].reduce((count, methods) =>
      count + (methods instanceof Map ? methods.size : 0), 0);
    this.#migrate = !!this.#file && this.loaded;
  }

  hydrate(module) {
    module.waJavaJitCache = this;
    return this.ready;
  }

  get loaded() { return this.stats.javaTier1CacheLoaded !== 0; }
  get(dex, method) { return this.#entries.get(dex)?.get(method); }
  discard(dex, method) { this.#entries.get(dex)?.delete(method); }

  put(dex, method, bytes) {
    if (this.#closed || typeof dex !== 'string' || !dex || !Number.isInteger(method) || method < 0 ||
        method > 0xffffffff || !(bytes instanceof Uint8Array) || !bytes.length) return;
    let methods = this.#pending.get(dex);
    if (!methods) this.#pending.set(dex, methods = new Map());
    methods.set(method, bytes);
  }

  flush() {
    if (this.#closed || (!this.#pending.size && !this.#migrate)) return this.#flush;
    return this.#flush ??= this.#save().finally(() => { this.#flush = undefined; });
  }

  async #save() {
    const context = await this.context();
    if (!context) return;
    while (!this.#closed && (this.#pending.size || this.#migrate)) {
      const pending = this.#pending;
      this.#pending = new Map();
      if (this.#file) {
        try {
          const saved = await this.#file.save(context.digest, () => this.#closed, old => {
            const dexes = unpackJavaJit(old) ?? new Map();
            if (!old) mergeJavaMethods(dexes, this.#entries);
            mergeJavaMethods(dexes, pending);
            return packJavaJit(dexes);
          });
          if (saved) {
            this.#migrate = false;
            continue;
          }
        } catch { /* Preserve the IndexedDB fallback for denied or full OPFS. */ }
      }
      if (this.#closed || !pending.size) return;
      try {
        await accessJitRecord(this.database, this.key, old => {
          const dexes = old?.version === JAVA_JIT_FORMAT_VERSION && old.context === context.identity && old.dexes instanceof Map
            ? old.dexes : new Map();
          mergeJavaMethods(dexes, pending);
          return { version: JAVA_JIT_FORMAT_VERSION, context: context.identity, dexes };
        });
      } catch {
        if (!this.#closed) {
          mergeJavaMethods(pending, this.#pending);
          this.#pending = pending;
        }
        return;
      }
    }
  }

  close() {
    this.#closed = true;
    this.#entries.clear();
    this.#pending.clear();
    this.#record = undefined;
  }
}

// WDEX header: magic, schema, total size, entry count, 64 ASCII key bytes, last use.
// The table holds (classes number, uncompressed size, ZIP CRC32) for each payload, in order.
function unpackDexHeader(access, key) {
  const size = access.getSize();
  if (size < dexHeaderBytes || size > maxDexBundleBytes) return null;
  const header = new Uint8Array(dexHeaderBytes);
  if (access.read(header, { at: 0 }) !== header.byteLength) return null;
  const view = new DataView(header.buffer);
  if (view.getUint32(0, true) !== dexMagic || view.getUint32(4, true) !== CACHE_SCHEMA_VERSION ||
      view.getUint32(8, true) !== size ||
      !encoder.encode(key).every((byte, index) => byte === header[dexKeyOffset + index])) return null;
  const count = view.getUint32(12, true);
  if (!count || count * (dexEntryBytes + 1) > size - dexHeaderBytes) return null;
  const table = new Uint8Array(count * dexEntryBytes);
  if (access.read(table, { at: dexHeaderBytes }) !== table.byteLength) return null;
  const fields = new DataView(table.buffer);
  let offset = dexHeaderBytes + table.byteLength, previous = 0;
  const entries = [];
  for (let i = 0; i < table.byteLength; i += dexEntryBytes) {
    const number = fields.getUint32(i, true);
    const length = fields.getUint32(i + 4, true);
    const crc = fields.getUint32(i + 8, true);
    if (number <= previous || !length || length > size - offset) return null;
    entries.push({ number, length, crc, offset });
    previous = number;
    offset += length;
  }
  return offset === size ? entries : null;
}

function packDexHeader(key, entries, size) {
  const header = new Uint8Array(dexHeaderBytes + entries.length * dexEntryBytes);
  const view = new DataView(header.buffer);
  view.setUint32(0, dexMagic, true);
  view.setUint32(4, CACHE_SCHEMA_VERSION, true);
  view.setUint32(8, size, true);
  view.setUint32(12, entries.length, true);
  header.set(encoder.encode(key), dexKeyOffset);
  view.setFloat64(dexUseOffset, Date.now(), true);
  for (const [index, { number, crc, length }] of entries.entries()) {
    const offset = dexHeaderBytes + index * dexEntryBytes;
    view.setUint32(offset, number, true);
    view.setUint32(offset + 4, length, true);
    view.setUint32(offset + 8, crc, true);
  }
  return header;
}

async function listOldCacheFiles(directory, current, pattern) {
  const bundles = [];
  for await (const [name, handle] of directory.entries()) {
    if (name === current || !pattern.test(name) || handle.kind !== 'file') continue;
    const file = await handle.getFile();
    bundles.push({ name, used: file.lastModified });
  }
  return bundles.sort((a, b) => a.used - b.used);
}

async function saveCacheFile(directory, name, closed, write, pattern = /^[0-9a-f]{64}\.dex$/) {
  let older;
  while (!closed()) {
    try {
      await write();
      return;
    } catch (error) {
      if (error.name !== 'QuotaExceededError' || closed()) throw error;
      older ??= await listOldCacheFiles(directory, name, pattern);
      let freed = false;
      while (older.length && !closed() && !freed) {
        const { name: candidate } = older.shift();
        try {
          await directory.removeEntry(candidate);
          freed = true;
        } catch {
          // A concurrent reader may still hold this file open.
        }
      }
      if (!freed) throw error;
    }
  }
}

class DexCache {
  #access;
  #cached;
  #entries = [];
  #expected = 0;
  #size = 0;
  #closed = false;
  #flush;
  #location;

  constructor(storage, locks, apkKey, stats) {
    this.stats = stats;
    this.locks = locks;
    this.#location = Promise.all([Promise.resolve().then(() => storage.getDirectory()), apkKey]).catch(() => []);
    this.ready = this.#load();
  }

  async #load() {
    let access;
    try {
      const [root, key] = await this.#location;
      if (!key || !root || this.#closed || this.#expected) return;
      const directory = await root.getDirectoryHandle(dexDirectory);
      const file = await directory.getFileHandle(`${key}.dex`);
      access = await file.createSyncAccessHandle({ mode: 'read-only' });
      if (!this.#closed && !this.#expected) {
        this.#cached = unpackDexHeader(access, key);
        if (this.#cached) {
          this.#access = access;
          access = undefined;
        }
      }
    } catch {
      // Missing, inaccessible and corrupt files all use APK extraction.
    } finally {
      try { access?.close(); }
      catch { /* The cache is optional. */ }
    }
  }

  begin(count) {
    if (this.#closed || this.#expected || !Number.isSafeInteger(count) || count <= 0 ||
        dexHeaderBytes + count * (dexEntryBytes + 1) > maxDexBundleBytes) return false;
    this.#expected = count;
    this.#size = dexHeaderBytes + count * dexEntryBytes;
    if (this.#cached?.length !== count) this.closeReader();
    return true;
  }

  read(index, number, crc, target) {
    const entry = this.#cached?.[index];
    return entry?.number === number && entry.crc === crc && entry.length === target.byteLength &&
      this.#access.read(target, { at: entry.offset }) === target.byteLength;
  }

  record(number, crc, pointer, length, hit) {
    if (hit) ++this.stats.dexCacheHits;
    else {
      ++this.stats.dexCacheMisses;
      this.closeReader();
    }
    this.#size += length;
    if (this.#size <= maxDexBundleBytes && this.locks) this.#entries.push({ number, crc, pointer, length, hit });
  }

  closeReader() {
    try { this.#access?.close(); }
    catch { /* A storage failure must not affect the Activity. */ }
    this.#access = this.#cached = undefined;
  }

  get readyToFlush() {
    return !this.#closed && this.#expected > 0 && this.#entries.length === this.#expected;
  }

  flush(heap) {
    if (!this.readyToFlush) return this.#flush;
    const entries = this.#entries.sort((a, b) => a.number - b.number);
    this.#entries = [];
    this.closeReader();
    return this.#flush = this.#save(heap, entries).catch(() => {});
  }

  async #save(heap, entries) {
    const [root, key] = await this.#location;
    if (!root || !key || this.#closed) return;
    const name = `${key}.dex`;
    await this.locks.request(dexDirectory, async () => {
      if (this.#closed) return;
      const directory = await root.getDirectoryHandle(dexDirectory, { create: true });
      if (entries.every(entry => entry.hit)) {
        // Refresh the file's mtime for LRU without rewriting its payload.
        const file = await directory.getFileHandle(name);
        const access = await file.createSyncAccessHandle();
        try {
          const used = new Float64Array([Date.now()]);
          access.write(used, { at: dexUseOffset });
          access.flush();
        } finally {
          access.close();
        }
        return;
      }
      const header = packDexHeader(key, entries, this.#size);
      await saveCacheFile(directory, name, () => this.#closed, () => this.#write(directory, name, heap, entries, header));
    });
  }

  async #write(directory, name, heap, entries, header) {
    if (this.#closed) return;
    const file = await directory.getFileHandle(name, { create: true });
    const output = await file.createWritable();
    let committed = false;
    try {
      await output.write(header);
      // The ART containers own these ranges until the foreground VM is destroyed.
      // Copy in bounded chunks since a writable stream may reject SharedArrayBuffer views.
      const staging = new Uint8Array(Math.min(this.#size, dexWriteBytes));
      for (const { pointer, length } of entries) {
        const end = pointer + length;
        for (let at = pointer; at < end; at += staging.byteLength) {
          if (this.#closed) return;
          const source = heap().subarray(at, Math.min(end, at + staging.byteLength));
          staging.set(source);
          await output.write(staging.subarray(0, source.byteLength));
        }
      }
      if (this.#closed) return;
      await output.close();
      committed = true;
    } finally {
      if (!committed) await output.abort().catch(() => {});
    }
  }

  close() {
    this.#closed = true;
    this.closeReader();
    this.#entries = [];
  }
}

// The class linker owns the format and validates the ZIP CRCs before using it.
// A separate file keeps the warm directory read independent of inflated shards.
class DexClassCache {
  #access;
  #pending;
  #location;
  #flush;
  #closed = false;
  #readerClosed = false;

  constructor(storage, locks, apkKey) {
    this.locks = locks;
    this.#location = Promise.all([Promise.resolve().then(() => storage.getDirectory()), apkKey]).catch(() => []);
    this.ready = this.#load().catch(() => {});
  }

  async #load() {
    const [root, key] = await this.#location;
    if (!root || !key || this.#readerClosed) return;
    const directory = await root.getDirectoryHandle(dexClassDirectory);
    const handle = await directory.getFileHandle(`${key}.classes`);
    const access = await handle.createSyncAccessHandle({ mode: 'read-only' });
    if (this.#readerClosed) access.close();
    else this.#access = access;
  }

  size() { return this.#access?.getSize() ?? 0; }

  read(offset, target) {
    return this.#access?.read(target, { at: offset }) === target.byteLength;
  }

  store(parts) {
    if (this.#closed || !this.locks) return;
    this.closeReader();
    // WASM supplies some parts from its stack. Take a copy before returning.
    this.#pending = parts.map(part => part.slice());
  }

  closeReader() {
    this.#readerClosed = true;
    try { this.#access?.close(); }
    catch { /* Storage is optional. */ }
    this.#access = undefined;
  }

  flush() {
    if (!this.#pending || this.#closed) return this.#flush;
    const pending = this.#pending;
    this.#pending = undefined;
    return this.#flush = this.#save(pending).catch(() => {});
  }

  async #save(parts) {
    const [root, key] = await this.#location;
    if (!root || !key || this.#closed) return;
    await this.locks.request(dexClassDirectory, async () => {
      if (this.#closed) return;
      const directory = await root.getDirectoryHandle(dexClassDirectory, { create: true });
      const name = `${key}.classes`;
      await saveCacheFile(directory, name, () => this.#closed, async () => {
        const handle = await directory.getFileHandle(name, { create: true });
        const output = await handle.createWritable();
        let committed = false;
        try {
          for (const part of parts) await output.write(part);
          if (this.#closed) return;
          await output.close();
          committed = true;
        } finally {
          if (!committed) await output.abort().catch(() => {});
        }
      }, /^[0-9a-f]{64}\.classes$/);
    });
  }

  close() {
    this.#closed = true;
    this.closeReader();
    this.#pending = undefined;
  }
}

export function createApkDexStats() {
  return { dexCacheHits: 0, dexCacheMisses: 0, dexClassCacheHits: 0, dexClassCacheMisses: 0,
    loadedDexFiles: 0, loadedDexBytes: 0 };
}

export function createBootCache(packageName, source, options = {}) {
  const stats = { jitCacheHits: 0, jitCacheMisses: 0, jitCacheLoaded: 0,
    ...createApkDexStats(), bootCacheLoadMs: 0 };
  let indexedDB, storage, locks;
  try { indexedDB = globalThis.indexedDB; }
  catch { /* IndexedDB is disabled. */ }
  try {
    storage = globalThis.navigator?.storage;
    locks = globalThis.navigator?.locks;
  } catch { /* OPFS is disabled. */ }
  const start = performance.now();
  const jitStorage = storage?.getDirectory ? storage : undefined;
  const dexStorage = options.dex && storage?.getDirectory ? storage : undefined;
  // DEX bundles contain APK bytes and the full APK class directory. The VM
  // validates their formats and ZIP entries before linking against the active
  // framework. Native JIT records are validated against the loaded runtime.
  const key = indexedDB || jitStorage
    ? options.apkKey ?? Promise.resolve(source).then(bytes => deriveApkKey(packageName, bytes)).catch(() => null)
    : null;
  let reader;
  const readOnWorker = options.readJitOnWorker && typeof Worker === 'function' ? args => {
    const client = reader ??= new WorkerClient(import.meta.url, jitReaderName);
    const timeout = setTimeout(() => client.close(), jitReaderTimeoutMs);
    return client.request('read', args).finally(() => clearTimeout(timeout));
  } : undefined;
  const jit = indexedDB || jitStorage
    ? new JitCache(indexedDB, jitStorage, locks, key, stats, options.nativeWorkers, readOnWorker) : undefined;
  let javaJit;
  if ((indexedDB || jitStorage) && options.javaJit) {
    stats.javaTier1CacheLoaded = 0;
    const scope = javaApkKey(packageName, key, options.javaJit.apk ?? source).catch(() => null);
    javaJit = new JavaJitCache(indexedDB, jitStorage, locks, scope, options.javaJit, stats, readOnWorker);
  }
  const dex = dexStorage ? new DexCache(dexStorage, locks, key, stats) : undefined;
  const dexClasses = dexStorage ? new DexClassCache(dexStorage, locks, key) : undefined;
  if (options.appData) Object.assign(stats, {
    appDataRestoredFiles: 0, appDataRestoredBytes: 0, appDataSavedFiles: 0, appDataFlushes: 0, appDataErrors: 0,
  });
  const appData = options.appData && storage?.getDirectory ? new AppDataCache(storage, locks, packageName, stats) : undefined;
  const watch = appData && packageName === douyinPackageName ? {
    includes: isDouyinRateSettingsPath,
    onChange(entries, restored) {
      const settings = parseDouyinRateSettings(entries);
      const hardware = usesHardwareDecoder(settings);
      if (restored) stats.douyinRateSettingsRestored = hardware;
      else {
        stats.douyinRateSettings = settings;
        stats.douyinRateSettingsObservedAt = Date.now();
      }
      return hardware;
    },
  } : undefined;
  const storageEstimate = appData && storage.estimate?.().catch(() => undefined);
  const jitPreloaded = Promise.all([jit?.preloaded, javaJit?.preloaded]).then(() => {
    reader?.close();
    reader = undefined;
  });
  const ready = Promise.all([jitPreloaded, dex?.ready, dexClasses?.ready]).then(() => {
    if (key) stats.bootCacheLoadMs = performance.now() - start;
  });
  const flushJavaJit = module => {
    if (!javaJit) return;
    module._wa_system_app_flush_java_jit_cache?.();
    return javaJit.flush();
  };
  const flushBoot = module => Promise.all([jit?.flush(), dex?.flush(() => module.HEAPU8), dexClasses?.flush(),
    flushJavaJit(module)]);
  const flushAppData = (module, options) => {
    if (!appData) return;
    // AppData calls these immediately before collecting dirty paths, after
    // its asynchronous storage wait. Publish worker writes in that same turn.
    const sync = name => module[name] || module.waFlushMemfsWrites ? () => {
      module[name]?.();
      module.waFlushMemfsWrites?.();
    } : undefined;
    return appData.flush({ FS: module.FS,
      _wa_system_app_sync_data: sync('_wa_system_app_sync_data'),
      _wa_system_app_sync_preferences: sync('_wa_system_app_sync_preferences'),
    }, options);
  };
  const flush = (module, options) => Promise.all([flushBoot(module), flushAppData(module, options)]);
  let scheduled = false, stopped = false, timer, javaFlushTimer, appDataTimer, savingAppData = false;
  let nextAppDataFlush, lastBulkFlush = -Infinity;
  let bulkIdleSince = -Infinity;
  let lastJavaFlush = -Infinity;
  function stopScheduling() {
    stopped = true;
    clearTimeout(timer);
    clearTimeout(javaFlushTimer);
    clearInterval(appDataTimer);
  }
  function closeBootArtifacts() {
    jit?.close();
    javaJit?.close();
    dex?.close();
    dexClasses?.close();
    reader?.close();
    reader = undefined;
  }
  return { jit, javaJit, dex, dexClasses, stats, ready, flush, flushBoot, flushJavaJit, flushAppData,
    async hydrate(module, preloadBudget) {
      const artifacts = Promise.all([ready, jit?.hydrate(module), javaJit?.hydrate(module)]);
      const [, estimate] = await Promise.all([appData?.hydrate(module, watch), storageEstimate,
        preloadBudget ? Promise.race([artifacts, preloadBudget]) : artifacts]);
      if (preloadBudget && stats.appDataRestoredFiles > 0) {
        // A returning guest can reuse verified code from its first calls.
        // Give in-flight reads one additional bounded wait after restoration.
        let timer;
        try {
          const deadline = new Promise(resolve => { timer = setTimeout(resolve, jitReaderTimeoutMs); });
          await Promise.race([artifacts, deadline]);
        } finally {
          clearTimeout(timer);
        }
      }
      module.waStorageEstimate = estimate;
    },
    scheduleFlush(module, isPlaying) {
      if (stopped) return;
      if (!scheduled && (jit || javaJit || dex || dexClasses)) {
        scheduled = true;
        lastJavaFlush = performance.now();
        timer = setTimeout(() => void flushBoot(module), 0);
      } else if (dex?.readyToFlush) {
        // Lazy DEX resolution can finish long after the first frame. Commit
        // the verified shards while the tab is open so reload can reuse them.
        void dex.flush(() => module.HEAPU8);
      }
      if (javaJit && !isPlaying?.() && performance.now() - lastJavaFlush >= 60_000) {
        lastJavaFlush = performance.now();
        clearTimeout(javaFlushTimer);
        javaFlushTimer = setTimeout(() => void flushJavaJit(module), 0);
      }
      if (appData && appDataTimer === undefined) {
        nextAppDataFlush = performance.now() + 4_000;
        appDataTimer = setInterval(async () => {
          appData.pollWatchedFiles(module);
          const now = performance.now();
          if (isPlaying?.()) bulkIdleSince = undefined;
          else bulkIdleSince ??= now;
          if (savingAppData || now < nextAppDataFlush) return;
          // Every commit replaces the archive. Batch both preference and bulk
          // writes while leaving explicit lifecycle checkpoints immediate.
          savingAppData = true;
          nextAppDataFlush = now + 12_000;
          const preferencesOnly = bulkIdleSince === undefined || now - bulkIdleSince < 5_000 ||
            now - lastBulkFlush < 24_000;
          if (!preferencesOnly) lastBulkFlush = now;
          try { await flushAppData(module, { preferencesOnly }); }
          finally { savingAppData = false; }
        }, 1000);
      }
    },
    stopScheduling, closeBootArtifacts,
    close() {
      stopScheduling();
      appData?.close();
      closeBootArtifacts();
    },
  };
}

if (typeof DedicatedWorkerGlobalScope === 'function' && self instanceof DedicatedWorkerGlobalScope &&
    self.name === jitReaderName) {
  self.addEventListener('message', async ({ data: { id, args } }) => {
    const { file, key, magic, version, shared, context } = args;
    try {
      const result = await JitFile.readFile(file, key, { magic, version }, shared, context, () => false);
      // The native table and payload are already shared. Transfer the Java
      // buffers and small commit headers without structured-cloning their bytes.
      const transfer = result
        ? [result.header.buffer, result.table.buffer, result.payload.buffer].filter(buffer => buffer instanceof ArrayBuffer)
        : [];
      self.postMessage({ id, result }, transfer);
    } catch (error) {
      self.postMessage({ id, error: error.message });
    }
  });
}
