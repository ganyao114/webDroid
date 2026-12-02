import { AppDataCache } from './app_data.mjs';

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
const dexDirectory = 'wa-dex-cache-v1';
const maxDexBundleBytes = 0xffffffff; // WDEX stores length and offsets as uint32.
const dexMagic = 0x58454457; // WDEX
const dexHeaderBytes = 88;
const dexKeyOffset = 16;
const dexUseOffset = 80;
const dexEntryBytes = 12;
const dexWriteBytes = 2 * miB;
const dexClassDirectory = 'wa-dex-classes-v1';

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

function indexJitChunk(buffer, abi, share, local) {
  const chunk = inspectJitChunk(buffer, abi);
  if (!chunk || buffer.byteLength > 0xffffffff) return;
  const { view, count } = chunk;
  let capacity = 1;
  while (capacity * 2 < count * 3) capacity *= 2;
  const mask = capacity - 1;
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
  const keys = new BigUint64Array(tableBuffer);
  const ranges = new Uint32Array(tableBuffer);
  let loaded = count;
  for (let offset = jitHeaderBytes; offset < buffer.byteLength;) {
    const pc = view.getBigUint64(offset, true), hash = view.getBigUint64(offset + 8, true);
    const length = view.getUint32(offset + 16, true);
    offset += jitEntryBytes;
    const slot = probeJitIndex(keys, ranges, mask, pc, hash);
    if (ranges[slot * 6 + 5]) return; // Duplicate key.
    keys[slot * 3] = pc;
    keys[slot * 3 + 1] = hash;
    ranges[slot * 6 + 4] = offset;
    ranges[slot * 6 + 5] = length;
    if (local.size && local.has(jitKey(pc, hash))) --loaded;
    offset += length;
  }
  return { keys, ranges, bytesBuffer, mask, loaded, shared: !!share && tableBuffer instanceof SharedArrayBuffer };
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

class JitCache {
  #entries = new Map();
  #pending = new Map();
  #abi;
  #record;
  #index;
  #workerLookups;
  #flush;
  #closed = false;

  constructor(indexedDB, apkKey, stats, shareWithWorkers) {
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
    this.preloaded = accessJitRecord(indexedDB, apkKey).then(record => {
      if (!this.#closed) this.#record = record;
    }).catch(() => {});
  }

  hydrate(module) {
    if (this.#closed || this.ready) return this.ready;
    const abi = module._wa_dbt_jit_cache_abi?.();
    if (typeof abi === 'bigint') this.#abi = BigInt.asUintN(64, abi);
    return this.ready = this.preloaded.then(() => {
      const record = this.#record;
      this.#record = undefined;
      if (this.#closed || this.#abi === undefined) return;
      this.#index = indexJitChunk(record, this.#abi, this.#workerLookups, this.#entries);
      if (this.#index) this.stats.jitCacheLoaded += this.#index.loaded;
    }).catch(() => {});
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
    const key = jitKey(BigInt.asUintN(64, pc), BigInt.asUintN(64, hash));
    this.#entries.set(key, bytes);
    this.#pending.set(key, bytes);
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
    if (this.#closed || !this.#pending.size) return this.#flush;
    if (this.#flush) return this.#flush.then(() => this.flush());
    return this.#flush = this.#save().catch(() => {}).finally(() => { this.#flush = undefined; });
  }

  async #save() {
    await this.ready;
    if (this.#closed) return;
    const pending = this.#pending;
    this.#pending = new Map();
    // Merge inside the transaction so concurrent launches do not replace each other's entries.
    await accessJitRecord(this.indexedDB, this.apkKey, record => {
      const entries = unpackJitChunk(record, this.#abi) ?? new Map();
      for (const [key, bytes] of pending) entries.set(key, bytes);
      let size = jitHeaderBytes;
      for (const bytes of entries.values()) size += jitEntryBytes + bytes.byteLength;
      return packJitChunk(entries, size, this.#abi);
    });
  }

  close() {
    this.#closed = true;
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

class JavaJitCache {
  #entries = new Map();
  #pending = new Map();
  #context;
  #hasRecord = false;
  #flush;
  #closed = false;

  constructor(database, key, { abi, classpath = [] }, stats) {
    this.database = database;
    this.key = key;
    this.stats = stats;
    this.context = () => this.#context ??= Promise.resolve().then(() => Promise.all([
      typeof abi === 'function' ? abi() : abi, ...classpath.map(sha256),
    ])).then(([runtime, ...dex]) => runtime && JSON.stringify([runtime, ...dex])).catch(() => null);
    this.preloaded = accessJitRecord(database, key).catch(() => null);
    this.ready = this.#load();
  }

  async #load() {
    const record = await this.preloaded;
    if (this.#closed || record?.version !== JAVA_JIT_FORMAT_VERSION || !(record.dexes instanceof Map)) return;
    this.#hasRecord = true;
    const context = await this.context();
    if (this.#closed || !context || record.context !== context) return;
    // IndexedDB restores the method maps. Inspect a method's binary record
    // only when the compiler requests it.
    this.#entries = record.dexes;
    this.stats.javaTier1CacheLoaded = [...this.#entries.values()].reduce((count, methods) =>
      count + (methods instanceof Map ? methods.size : 0), 0);
  }

  hydrate(module) {
    module.waJavaJitCache = this;
    if (this.#hasRecord) return this.ready;
  }

  get loaded() { return this.stats.javaTier1CacheLoaded !== 0; }
  get(dex, method) { return this.#entries.get(dex)?.get(method); }
  discard(dex, method) { this.#entries.get(dex)?.delete(method); }

  put(dex, method, bytes) {
    if (this.#closed) return;
    let methods = this.#pending.get(dex);
    if (!methods) this.#pending.set(dex, methods = new Map());
    methods.set(method, bytes);
  }

  flush() {
    if (this.#closed || !this.#pending.size) return this.#flush;
    return this.#flush ??= this.#save().finally(() => { this.#flush = undefined; });
  }

  async #save() {
    const context = await this.context();
    if (!context) return;
    while (!this.#closed && this.#pending.size) {
      const pending = this.#pending;
      this.#pending = new Map();
      try {
        await accessJitRecord(this.database, this.key, old => {
          const dexes = old?.version === JAVA_JIT_FORMAT_VERSION && old.context === context && old.dexes instanceof Map
            ? old.dexes : new Map();
          mergeJavaMethods(dexes, pending);
          return { version: JAVA_JIT_FORMAT_VERSION, context, dexes };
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

async function listOldDexBundles(directory, current, pattern = /^[0-9a-f]{64}\.dex$/) {
  const bundles = [];
  for await (const [name, handle] of directory.entries()) {
    if (name === current || !pattern.test(name) || handle.kind !== 'file') continue;
    const file = await handle.getFile();
    bundles.push({ name, used: file.lastModified });
  }
  return bundles.sort((a, b) => a.used - b.used);
}

async function saveDexBundle(directory, name, closed, write, pattern) {
  let older;
  while (!closed()) {
    try {
      await write();
      return;
    } catch (error) {
      if (error.name !== 'QuotaExceededError' || closed()) throw error;
      older ??= await listOldDexBundles(directory, name, pattern);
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
      await saveDexBundle(directory, name, () => this.#closed, () => this.#write(directory, name, heap, entries, header));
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
      await saveDexBundle(directory, name, () => this.#closed, async () => {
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
  if (options.dex || options.appData) {
    try {
      storage = globalThis.navigator?.storage;
      locks = globalThis.navigator?.locks;
    } catch { /* OPFS is disabled. */ }
  }
  const start = performance.now();
  const dexStorage = options.dex && storage?.getDirectory ? storage : undefined;
  // DEX bundles contain APK bytes and the full APK class directory. The VM
  // validates their formats and ZIP entries before linking against the active
  // framework. Native JIT records are validated against the loaded runtime.
  const key = indexedDB || dexStorage
    ? options.apkKey ?? Promise.resolve(source).then(bytes => deriveApkKey(packageName, bytes)).catch(() => null)
    : null;
  const jit = indexedDB ? new JitCache(indexedDB, key, stats, options.nativeWorkers) : undefined;
  let javaJit;
  if (indexedDB && options.javaJit) {
    stats.javaTier1CacheLoaded = 0;
    const scope = javaApkKey(packageName, key, options.javaJit.apk ?? source).catch(() => null);
    javaJit = new JavaJitCache(indexedDB, scope, options.javaJit, stats);
  }
  const dex = dexStorage ? new DexCache(dexStorage, locks, key, stats) : undefined;
  const dexClasses = dexStorage ? new DexClassCache(dexStorage, locks, key) : undefined;
  if (options.appData) Object.assign(stats, {
    appDataRestoredFiles: 0, appDataRestoredBytes: 0, appDataSavedFiles: 0, appDataFlushes: 0, appDataErrors: 0,
  });
  const appData = options.appData && storage?.getDirectory ? new AppDataCache(storage, locks, packageName, stats) : undefined;
  const storageEstimate = appData && storage.estimate?.().catch(() => undefined);
  const ready = Promise.all([jit?.preloaded, dex?.ready, dexClasses?.ready, javaJit?.preloaded]).then(() => {
    if (key) stats.bootCacheLoadMs = performance.now() - start;
  });
  const flushJavaJit = module => {
    if (!javaJit) return;
    module._wa_system_app_flush_java_jit_cache?.();
    return javaJit.flush();
  };
  const flushBoot = module => Promise.all([jit?.flush(), dex?.flush(() => module.HEAPU8), dexClasses?.flush(),
    flushJavaJit(module)]);
  const flush = (module, options) => Promise.all([flushBoot(module), appData?.flush(module, options)]);
  let scheduled = false, stopped = false, timer, javaFlushTimer, appDataTimer, savingAppData = false;
  let lastAppDataFlush = -Infinity, lastBulkFlush = -Infinity;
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
  }
  return { jit, javaJit, dex, dexClasses, stats, ready, flush, flushBoot, flushJavaJit,
    flushAppData: (module, options) => appData?.flush(module, options),
    async hydrate(module, preload) {
      const nativeReady = jit?.hydrate(module);
      const javaReady = preload ? preload.then(() => javaJit?.hydrate(module)) : javaJit?.hydrate(module);
      const [, estimate] = await Promise.all([appData?.hydrate(module), storageEstimate, javaReady,
        preload ? Promise.race([nativeReady, preload]) : nativeReady]);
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
      if (appData && appDataTimer === undefined) appDataTimer = setInterval(async () => {
        // Each commit replaces the archive. Batch ordinary app files across
        // multiple preference polls, even if playback hasn't started yet.
        const now = performance.now();
        if (savingAppData || now - lastAppDataFlush < 4000) {
          // Observe shared preference writes promptly. The archive can wait
          // for the next batch, with the file's modification time intact.
          module._wa_system_app_sync_preferences?.();
          return;
        }
        savingAppData = true;
        lastAppDataFlush = now;
        const preferencesOnly = now - lastBulkFlush < (isPlaying?.() ? 20_000 : 12_000);
        if (!preferencesOnly) lastBulkFlush = now;
        try { await appData.flush(module, { preferencesOnly }); }
        finally { savingAppData = false; }
      }, 1000);
    },
    stopScheduling, closeBootArtifacts,
    close() {
      stopScheduling();
      appData?.close();
      closeBootArtifacts();
    },
  };
}
