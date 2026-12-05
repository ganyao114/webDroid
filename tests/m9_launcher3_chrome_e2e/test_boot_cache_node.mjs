import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import { once } from 'node:events';
import * as fs from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { test } from 'node:test';
import { fileURLToPath } from 'node:url';
import { promisify } from 'node:util';
import { crc32 } from 'node:zlib';

import { AppDataCache, inspectSavedAppData, readAppDataArchive, saveAppDataArchive } from '../../web/launcher/app_data.mjs';
import { CACHE_SCHEMA_VERSION, JIT_FORMAT_VERSION, createBootCache, deriveApkKey } from '../../web/launcher/boot_cache.mjs';

const packageName = 'org.wasmandroid.cachetest';
const apk = new Uint8Array(32 * 1024);
const wasm = Uint8Array.of(0, 97, 115, 109, 1, 0, 0, 0);
const pc = 0xf123456789abcdefn;
const hash = 0xff98765432101234n;
const nativeAbi = 0xfedcba9876543210n;
const jitHeaderBytes = 16;
const missing = () => new DOMException('File missing', 'NotFoundError');
const quota = () => new DOMException('Storage full', 'QuotaExceededError');
const javaDex = '32768:1234:0123456789abcdef0123456789abcdef01234567';
const javaOptions = { javaJit: { apk, abi: 'runtime-abi', classpath: [apk] } };

function installStorage(t, indexedDB, navigator) {
  for (const [name, value] of Object.entries({ indexedDB, navigator })) {
    const descriptor = Object.getOwnPropertyDescriptor(globalThis, name);
    Object.defineProperty(globalThis, name, { configurable: true, value });
    t.after(() => {
      if (descriptor) Object.defineProperty(globalThis, name, descriptor);
      else delete globalThis[name];
    });
  }
}

function indexedDb() {
  const records = new Map();
  const state = { records, denyWrites: false, opens: 0, reads: 0 };
  let storeExists = false;
  let transactions = Promise.resolve();
  const db = {
    objectStoreNames: { contains: name => name === 'jit' && storeExists },
    createObjectStore(name) {
      assert.equal(name, 'jit');
      storeExists = true;
    },
    close() {},
    transaction(name, mode) {
      assert.equal(name, 'jit');
      const tx = { objectStore: () => store };
      const store = {
        get(key) {
          const request = {};
          transactions = transactions.then(() => {
            ++state.reads;
            request.result = structuredClone(records.get(key));
            request.onsuccess();
            if (!tx.error) tx.oncomplete();
          });
          return request;
        },
        put(value, key) {
          assert.equal(mode, 'readwrite');
          if (state.denyWrites) {
            tx.error = quota();
            tx.onabort();
          } else {
            records.set(key, structuredClone(value));
          }
        },
      };
      return tx;
    },
  };
  state.open = (name, version) => {
    assert.equal(name, 'wa-boot-cache-v1');
    assert.equal(version, CACHE_SCHEMA_VERSION);
    ++state.opens;
    const request = { result: db };
    queueMicrotask(() => {
      if (!storeExists) request.onupgradeneeded();
      request.onsuccess();
    });
    return request;
  };
  return state;
}

function nativeRuntime(abi = nativeAbi) {
  return { _wa_dbt_jit_cache_abi: () => BigInt.asIntN(64, abi) };
}

function nativeCache(source = apk, options) {
  const cache = createBootCache(packageName, source, options);
  void cache.hydrate(nativeRuntime());
  return cache;
}

test('Java JIT restores a large method index without decoding or compiling its bodies', async t => {
  installStorage(t, indexedDb(), undefined);
  t.mock.method(WebAssembly, 'compile', () => assert.fail('Loading the index must not compile Wasm'));
  const cold = createBootCache(packageName, apk, javaOptions);
  for (let method = 0; method < 10_000; ++method) cold.javaJit.put(javaDex, method, Uint8Array.of(method & 255));
  cold.javaJit.put(`${javaDex}b`, 25, Uint8Array.of(99));
  await cold.flush({});
  cold.close();

  const warm = createBootCache(packageName, apk, javaOptions);
  const module = {};
  await warm.hydrate(module);
  await warm.javaJit.ready;
  assert.equal(module.waJavaJitCache, warm.javaJit);
  assert.equal(warm.stats.javaTier1CacheLoaded, 10_001);
  assert.deepEqual(warm.javaJit.get(javaDex, 25), Uint8Array.of(25));
  assert.deepEqual(warm.javaJit.get(`${javaDex}b`, 25), Uint8Array.of(99));
  assert.equal(warm.javaJit.get(javaDex, 10_000), undefined);
  warm.close();
});

test('Java JIT invalidates on incompatible APK, classpath or runtime ABI', async t => {
  installStorage(t, indexedDb(), undefined);
  const cold = createBootCache(packageName, apk, javaOptions);
  cold.javaJit.put(javaDex, 1, wasm);
  await cold.flush({});
  cold.close();

  const changed = apk.slice();
  changed[5000] = 1;
  assert.equal(await deriveApkKey(packageName, changed), await deriveApkKey(packageName, apk));
  for (const overrides of [{ apk: changed }, { abi: 'other-runtime' }, { classpath: [changed] }]) {
    const warm = createBootCache(packageName, apk, { javaJit: { ...javaOptions.javaJit, ...overrides } });
    await warm.javaJit.ready;
    assert.equal(warm.stats.javaTier1CacheLoaded, 0);
    assert.equal(warm.javaJit.get(javaDex, 1), undefined);
    warm.close();
  }
});

test('Java JIT keys staged APK copies by the ZIP index and merges saves', async t => {
  installStorage(t, indexedDb(), undefined);
  const archive = apk.slice();
  const directory = 20_000;
  const end = archive.length - 22;
  const view = new DataView(archive.buffer);
  view.setUint32(directory, 0x02014b50, true);
  view.setUint32(end, 0x06054b50, true);
  view.setUint32(end + 12, 46, true);
  view.setUint32(end + 16, directory, true);
  const launch = (bytes, lastModified) => createBootCache(packageName, bytes, {
    javaJit: { ...javaOptions.javaJit, apk: new File([bytes], `${lastModified}.apk`, { lastModified }) },
  });
  const first = launch(archive, 10);
  const second = launch(archive, 20);
  first.javaJit.put(javaDex, 1, wasm);
  second.javaJit.put(javaDex, 2, wasm);
  await Promise.all([first.flush({}), second.flush({})]);
  first.close();
  second.close();
  const warm = launch(archive, 30);
  await warm.javaJit.ready;
  assert.equal(warm.stats.javaTier1CacheLoaded, 2);
  assert.deepEqual(warm.javaJit.get(javaDex, 1), wasm);
  warm.close();

  archive[directory + 16] ^= 1;
  const changed = launch(archive, 40);
  await changed.javaJit.ready;
  assert.equal(changed.stats.javaTier1CacheLoaded, 0);
  changed.close();
});

const wasmBuild = fileURLToPath(new URL('../../build-wasm/', import.meta.url));
const jitFixture = join(wasmBuild, 'tests/m7_aosp17_art_interp');
const dexWasmTest = join(jitFixture, 'test_dex_wasm_jit.js');
test('IndexedDB Java JIT records execute in a fresh Wasm Runtime with less compilation', {
  skip: !fs.existsSync(dexWasmTest) && 'Build the Wasm test_dex_wasm_jit target to run this test',
}, async t => {
  installStorage(t, indexedDb(), undefined);
  const folder = fs.mkdtempSync(join(tmpdir(), 'wa-java-jit-test-'));
  t.after(() => fs.rmSync(folder, { recursive: true, force: true }));
  const seed = join(folder, 'seed.json');
  const reload = join(folder, 'reload.json');
  const run = env => promisify(execFile)(process.execPath, [dexWasmTest,
    join(wasmBuild, 'runtime/android_system/upstream-framework/aosp17_upstream_framework.jar'),
    join(wasmBuild, 'runtime/android_system/aosp17-ui/aosp17_framework_core.dex'),
    join(jitFixture, 'fixtures/dex-wasm-jit/peer/classes.dex'),
    join(jitFixture, 'fixtures/dex-wasm-jit/probe/classes.dex'),
    '--persistent-cache',
  ], { env: { ...process.env, ...env } });
  const seeded = await run({ WA_TEST_JAVA_JIT_SEED: seed });
  const records = JSON.parse(fs.readFileSync(seed, 'utf8'));
  assert(records.length > 5);
  const cold = createBootCache(packageName, apk, javaOptions);
  for (const [dex, id, record] of records) cold.javaJit.put(dex, id, Uint8Array.from(Buffer.from(record, 'base64')));
  await cold.flush({});
  cold.close();
  const warm = createBootCache(packageName, apk, javaOptions);
  await warm.javaJit.ready;
  assert.equal(warm.stats.javaTier1CacheLoaded, records.length);
  fs.writeFileSync(reload, JSON.stringify(records.map(([dex, id]) =>
    [dex, id, Buffer.from(warm.javaJit.get(dex, id)).toString('base64')])));
  const { stdout } = await run({ WA_TEST_JAVA_JIT_RELOAD: reload });
  assert.match(stdout, /Java Wasm cache .* ms warm with \d+ hits/);
  let directCpu = 0, warmCpu = 0;
  for (const output of [seeded.stdout, stdout]) {
    const sample = output.match(/Java Wasm promotion CPU ([\d.]+) ms direct, [\d.]+ ms cold, ([\d.]+) ms warm/);
    assert(sample, output);
    directCpu += Number(sample[1]);
    warmCpu += Number(sample[2]);
    t.diagnostic(sample[0]);
  }
  assert(warmCpu < directCpu, `Warm promotion used ${warmCpu} ms of CPU versus ${directCpu} ms direct`);
  warm.close();
});

function opfs() {
  const directories = new Map();
  const state = { files: new Map(), directories, evicted: [], aborted: 0, writeFailures: 0,
    syncReads: [], syncHandles: 0, syncWriteFailures: 0, writeSizes: [] };
  let clock = 0;
  let locks = Promise.resolve();
  const directory = files => ({
    async *entries() { yield* files; },
    async removeEntry(name) {
      assert(files.delete(name));
      state.evicted.push(name);
    },
    async getFileHandle(name, { create = false } = {}) {
      if (!files.has(name)) {
        if (!create) throw missing();
        const file = { kind: 'file', content: new Uint8Array(), modified: ++clock };
        file.getFile = async () => Object.assign(new Blob([file.content]), { lastModified: file.modified });
        file.createSyncAccessHandle = async ({ mode } = {}) => {
          if (state.denySync) throw new DOMException('OPFS access denied', 'SecurityError');
          if (file.writer || (file.readers && mode !== 'read-only')) throw new DOMException('File locked', 'NoModificationAllowedError');
          if (mode === 'read-only') file.readers = (file.readers ?? 0) + 1;
          else file.writer = true;
          ++state.syncHandles;
          let closed = false;
          return {
            getSize: () => file.content.byteLength,
            read(target, { at }) {
              assert(!closed);
              if (mode === 'read-only') state.syncReads.push({ name, at, buffer: target.buffer });
              const source = file.content.subarray(at, at + target.byteLength);
              target.set(source);
              return source.byteLength;
            },
            write(source, { at }) {
              assert(!closed && mode !== 'read-only');
              if (state.syncWriteFailures > 0) {
                --state.syncWriteFailures;
                throw quota();
              }
              if (state.failCommit && at === 0) throw new DOMException('Interrupted commit', 'InvalidStateError');
              const end = at + source.byteLength;
              if (end > file.content.length) {
                const grown = new Uint8Array(end);
                grown.set(file.content);
                file.content = grown;
              }
              file.content.set(new Uint8Array(source.buffer, source.byteOffset, source.byteLength), at);
              file.modified = ++clock;
              return source.byteLength;
            },
            truncate(size) {
              assert(!closed && mode !== 'read-only');
              file.content = file.content.slice(0, size);
            },
            flush() {},
            close() {
              assert(!closed);
              closed = true;
              --state.syncHandles;
              if (mode === 'read-only') --file.readers;
              else file.writer = false;
            },
          };
        };
        file.createWritable = async () => {
          const chunks = [];
          return {
            async write(data) {
              state.writeSizes.push(data.size ?? data.byteLength);
              chunks.push(data instanceof Blob ? new Uint8Array(await data.arrayBuffer()) : data.slice());
            },
            async close() {
              if (state.writeFailures > 0) {
                --state.writeFailures;
                throw quota();
              }
              file.content = new Uint8Array(chunks.reduce((sum, bytes) => sum + bytes.byteLength, 0));
              let offset = 0;
              for (const bytes of chunks) {
                file.content.set(bytes, offset);
                offset += bytes.byteLength;
              }
              file.modified = ++clock;
            },
            async abort() { ++state.aborted; },
          };
        };
        files.set(name, file);
      }
      return files.get(name);
    },
  });
  state.navigator = {
    storage: { getDirectory: async () => ({
      async getDirectoryHandle(name, { create = false } = {}) {
        if (!directories.has(name)) {
          if (!create) throw missing();
          directories.set(name, name === 'wa-dex-cache-v1' ? state.files : new Map());
        }
        return directory(directories.get(name));
      },
    }) },
    locks: {
      request(name, options, operation = options) {
        assert.match(name, /^wa-(dex-cache-v1|app-data-v1\/[^/]+\.bin|(java-)?jit-cache-v1:[0-9a-f]{64}\.jit)$/);
        const held = locks.then(operation);
        locks = held.catch(() => {});
        return held;
      },
    },
  };
  return state;
}

test('APK keys agree for Blobs, memory and seekable sources and sample only three 4 KiB ranges', async () => {
  const key = await deriveApkKey(packageName, apk);
  const reads = [];
  const seekable = { size: apk.byteLength, read(target, offset) {
    reads.push([offset, target.byteLength]);
    target.set(apk.subarray(offset, offset + target.byteLength));
    return target.byteLength;
  } };
  assert.equal(await deriveApkKey(packageName, seekable), key);
  assert.deepEqual(reads, [[0, 4096], [14336, 4096], [28672, 4096]]);
  const slices = [];
  const blob = new class extends Blob {
    arrayBuffer() { assert.fail('APK fingerprint read the entire Blob'); }
    slice(start, end) {
      slices.push([start, end - start]);
      return super.slice(start, end);
    }
  }([apk]);
  assert.equal(await deriveApkKey(packageName, blob), key);
  assert.deepEqual(slices, reads);
  assert.equal(await deriveApkKey(packageName, new Blob([apk.subarray(0, 2)])),
    await deriveApkKey(packageName, apk.subarray(0, 2)));
  for (const [offset] of reads) {
    const changed = apk.slice();
    changed[offset] = 42;
    assert.notEqual(await deriveApkKey(packageName, changed), key);
  }
  assert.notEqual(await deriveApkKey('another.package', apk), key);
  assert.notEqual(await deriveApkKey(packageName, apk.subarray(0, -1)), key);
  await assert.rejects(deriveApkKey(packageName, { ...seekable, read: () => 1 }), /Short APK sample read/);
});

test('JIT flush packs one record with uint64 keys and restores synchronous warm hits', async t => {
  const database = indexedDb();
  installStorage(t, database, undefined);
  const cold = nativeCache();
  assert.equal(cold.jit.get(pc, hash), undefined);
  cold.jit.put(BigInt.asIntN(64, pc), BigInt.asIntN(64, hash), wasm);
  cold.jit.put(pc + 1n, hash, wasm);
  assert.equal(cold.stats.jitCacheMisses, 1);
  assert.equal(database.records.size, 0);
  await cold.jit.flush();
  assert.equal(database.records.size, 1);
  const record = new DataView(database.records.values().next().value);
  assert.equal(record.byteLength, jitHeaderBytes + 2 * (20 + wasm.byteLength));
  assert.equal(record.getUint32(4, true), JIT_FORMAT_VERSION);
  assert.equal(record.getBigUint64(8, true), nativeAbi);
  assert.equal(record.getBigUint64(jitHeaderBytes, true), pc);
  assert.equal(record.getBigUint64(jitHeaderBytes + 8, true), hash);
  cold.close();

  const reads = database.reads;
  const warm = nativeCache();
  const observed = [];
  const stopObserving = warm.jit.observePcs(address => observed.push(address));
  assert.deepEqual(observed, []);
  await warm.ready;
  assert.equal(database.reads - reads, 1);
  assert.equal(warm.stats.jitCacheLoaded, 2);
  assert.deepEqual(new Set(observed), new Set([pc, pc + 1n]));
  warm.jit.put(pc + 2n, hash, wasm);
  assert.equal(observed.at(-1), pc + 2n);
  stopObserving();
  warm.jit.put(pc + 3n, hash, wasm);
  assert.equal(observed.at(-1), pc + 2n);
  assert(warm.stats.bootCacheLoadMs >= 0);
  assert.deepEqual(warm.jit.get(pc, hash), wasm);
  assert(new WebAssembly.Module(warm.jit.get(pc + 1n, hash)) instanceof WebAssembly.Module);
  assert.equal(warm.jit.get(pc, hash - 1n), undefined);
  assert.equal(warm.stats.jitCacheHits, 2);
  assert.equal(warm.stats.jitCacheMisses, 1);
  warm.close();
});

function nativeJitUnit(result) {
  return Uint8Array.of(...wasm,
    1, 6, 1, 0x60, 1, 0x7f, 1, 0x7e, // (i32) -> i64
    2, 20, 1, 3, ...Buffer.from('svm'), 10, ...Buffer.from('unit_table'), 1, 0x70, 0, 0,
    3, 2, 1, 0,
    7, 7, 1, 3, ...Buffer.from('run'), 0, 0,
    10, 6, 1, 4, 0, 0x42, result, 0x0b);
}

function workerJitLookup() {
  // Execute the actual EM_JS bridge so this test also runs without a Wasm build.
  const source = fs.readFileSync(new URL('../../runtime/linker_ffi/wasm_jit.cpp', import.meta.url), 'utf8');
  const [, body] = source.match(/EM_JS\(int, LookupCachedJitUnit, \([\s\S]*?\), \{([\s\S]*?)\n\}\);/);
  const lookup = new Function('WebAssembly', 'Module', 'owner', 'pc', 'code_hash', 'abi', 'slot', body);
  const runtime = { Instance: WebAssembly.Instance,
    Module: new Proxy(WebAssembly.Module, {
      construct(target, [bytes], newTarget) {
        assert(!(bytes.buffer instanceof SharedArrayBuffer), 'Compilation requires a private copy of the unit');
        assert.equal(bytes.buffer.byteLength, bytes.byteLength, 'Only the matched unit should be copied');
        return Reflect.construct(target, [bytes], newTarget);
      },
    }),
  };
  return lookup.bind(null, runtime);
}

test('native JIT workers share the packed index and probe through collisions and wrap-around', async t => {
  const database = indexedDb();
  installStorage(t, database, undefined);
  const options = { nativeWorkers: true, apkKey: await deriveApkKey(packageName, apk) };
  // The stage key can start the IndexedDB read before the OPFS reader opens.
  const pendingApk = new Promise(() => {});
  const connect = cache => {
    const module = {};
    cache.jit.connectNativeWorkers(module);
    const bus = { ports: [], units: new Map(), ownerThread: true };
    module.waDbtNativeBuses.set(1, bus);
    return () => {
      const { port1, port2 } = new MessageChannel();
      t.after(() => { port1.close(); port2.close(); });
      // Match the native bus receiver's generation check before the cache listener runs.
      port1.onmessage = ({ data }) => {
        for (const unit of data) {
          const old = bus.units.get(unit.pc);
          if (!old || old.generation <= unit.generation) bus.units.set(unit.pc, unit);
        }
      };
      bus.ports.push(port1);
      return { port1, port2 };
    };
  };
  const snapshotFrom = async port => {
    const [[snapshot]] = await once(port, 'message');
    assert.deepEqual(Object.keys(snapshot).sort(), ['abi', 'bytesBuffer', 'generation', 'lookups', 'mask', 'pc', 'tableBuffer']);
    assert.equal(snapshot.pc, -1n);
    assert.equal(snapshot.generation, 0n);
    return snapshot;
  };
  // Four hashes for the same PC all start in slot 7 of the eight-slot table.
  const firstHash = (hash & ~7n) | ((7n ^ (hash >> 32n) ^ (pc >> 2n) ^ (pc >> 34n)) & 7n);
  const hashes = Array.from({ length: 4 }, (_, i) => firstHash + 8n * BigInt(i));
  const units = hashes.map((_, i) => nativeJitUnit(i + 1));

  const cold = nativeCache(pendingApk, options);
  await cold.ready;
  const { port1, port2 } = connect(cold)();
  const empty = await snapshotFrom(port2);
  assert.equal(empty.tableBuffer, undefined);
  assert.equal(empty.bytesBuffer, undefined);
  const rejected = once(port1, 'message');
  port2.postMessage([
    { generation: 5n, pc: pc + 1n, module: new WebAssembly.Module(wasm) },
    { generation: 4n, pc: pc + 1n, abi: nativeAbi, codeHash: hash, bytes: wasm },
    { generation: 5n, pc: pc + 2n, abi: nativeAbi ^ 1n, codeHash: hash, bytes: wasm },
  ]);
  await rejected;
  for (const [i, codeHash] of hashes.entries()) {
    const accepted = once(port1, 'message');
    port2.postMessage([{ generation: 5n + BigInt(i), pc, abi: nativeAbi, codeHash, bytes: units[i] }]);
    await accepted;
  }
  await cold.jit.flush();
  cold.close();

  const { promise: delayedKey, resolve: releaseKey } = Promise.withResolvers();
  const warm = nativeCache(pendingApk, { ...options, apkKey: delayedKey });
  const pending = nativeJitUnit(17);
  warm.jit.put(pc, hashes[0], pending);
  warm.jit.put(pc, firstHash + 32n, pending);
  assert.equal(warm.jit.get(pc, hashes[0]), pending);
  const addPort = connect(warm);
  const early = addPort().port2;
  assert.equal((await snapshotFrom(early)).tableBuffer, undefined);
  const first = snapshotFrom(early);
  releaseKey(options.apkKey);
  await warm.ready;
  assert.equal(warm.stats.jitCacheLoaded, 3);
  const snapshots = await Promise.all([first, ...Array.from({ length: 3 }, () => snapshotFrom(addPort().port2))]);
  assert.equal(warm.jit.get(pc, hashes[0]), pending);
  assert.equal(warm.jit.get(pc, firstHash + 32n), pending);
  const bytes = warm.jit.get(BigInt.asIntN(64, pc), BigInt.asIntN(64, hashes[1]));
  assert.deepEqual(bytes, units[1]);
  assert(bytes.buffer instanceof SharedArrayBuffer);
  assert.equal(warm.jit.get(pc + 1n, hash), undefined);

  const { tableBuffer, mask } = snapshots[0];
  assert(tableBuffer instanceof SharedArrayBuffer);
  assert.equal(mask, 7);
  assert.equal(tableBuffer.byteLength, (mask + 1) * 24);
  const keys = new BigUint64Array(tableBuffer);
  assert.deepEqual([keys[7 * 3 + 1], keys[1], keys[4], keys[7]], hashes);
  const lookup = workerJitLookup();
  const upgradedAbi = nativeAbi ^ 1n;
  // Writes to an unused slot and to a unit are visible through all four ports.
  keys[3 * 3] = pc;
  bytes[bytes.length - 2] = 23;
  for (const snapshot of snapshots) {
    assert(snapshot.tableBuffer instanceof SharedArrayBuffer);
    assert(snapshot.bytesBuffer instanceof SharedArrayBuffer);
    assert.equal(new BigUint64Array(snapshot.tableBuffer)[3 * 3], pc);
    assert.equal(new Uint8Array(snapshot.bytesBuffer)[bytes.byteOffset + bytes.length - 2], 23);
    const table = new WebAssembly.Table({ element: 'anyfunc', initial: 1 });
    const jit = { table, svm: { unit_table: table } };
    const worker = { waDbtJit: new Map([[1, jit]]),
      waDbtNativeBuses: new Map([[1, { units: new Map([[-1n, snapshot]]) }]]) };
    assert.equal(snapshot.abi, nativeAbi);
    assert.equal(lookup(worker, 1, pc, hashes[0], upgradedAbi, 1), 0);
    assert.equal(lookup(worker, 1, pc, hashes[0], nativeAbi, 1), 1);
    assert.equal(table.get(1)(0), 1n);
    assert.equal(lookup(worker, 1, BigInt.asIntN(64, pc), BigInt.asIntN(64, hashes[1]), BigInt.asIntN(64, nativeAbi), 2), 1);
    assert.equal(table.get(2)(0), 23n);
    assert.equal(lookup(worker, 1, pc, hashes[3], nativeAbi, 3), 1);
    assert.equal(table.get(3)(0), 4n);
    assert.equal(lookup(worker, 1, pc, firstHash + 32n, nativeAbi, 4), 0);
    assert.equal(lookup(worker, 1, pc ^ (1n << 62n), hashes[1], nativeAbi, 4), 0);
  }
  keys[3 * 3] = 0n;
  bytes[bytes.length - 2] = 2;
  assert.equal(warm.stats.jitWorkerCacheHits, 12);
  assert.equal(warm.stats.jitWorkerCacheMisses, 12);
  warm.close();

  const upgraded = createBootCache(packageName, pendingApk, options);
  await upgraded.hydrate(nativeRuntime(upgradedAbi));
  assert.equal(upgraded.stats.jitCacheLoaded, 0);
  assert.equal(upgraded.jit.get(pc, hashes[0]), undefined);
  const upgradedSnapshot = await snapshotFrom(connect(upgraded)().port2);
  assert.equal(upgradedSnapshot.abi, upgradedAbi);
  assert.equal(upgradedSnapshot.tableBuffer, undefined);
  upgraded.jit.put(pc, hashes[0], pending);
  await upgraded.jit.flush();
  upgraded.close();

  const reloaded = createBootCache(packageName, pendingApk, options);
  await reloaded.hydrate(nativeRuntime(upgradedAbi));
  assert.equal(reloaded.stats.jitCacheLoaded, 1);
  assert.deepEqual(reloaded.jit.get(pc, hashes[0]), pending);
  const reloadedSnapshot = await snapshotFrom(connect(reloaded)().port2);
  assert(reloadedSnapshot.tableBuffer instanceof SharedArrayBuffer);
  const table = new WebAssembly.Table({ element: 'anyfunc', initial: 1 });
  const worker = { waDbtJit: new Map([[1, { table, svm: { unit_table: table } }]]),
    waDbtNativeBuses: new Map([[1, { units: new Map([[-1n, reloadedSnapshot]]) }]]) };
  assert.equal(lookup(worker, 1, pc, hashes[0], upgradedAbi, 1), 1);
  assert.equal(table.get(1)(0), 17n);
  reloaded.close();
});

test('JIT loads reject stale keys, corrupt headers and truncated records', async t => {
  const database = indexedDb();
  installStorage(t, database, undefined);
  const cold = nativeCache();
  cold.jit.put(pc, hash, wasm);
  await cold.jit.flush();
  cold.close();
  const changed = apk.slice();
  changed[0] = 1;
  const stale = nativeCache(changed);
  await stale.ready;
  assert.equal(stale.jit.get(pc, hash), undefined);
  stale.close();

  const unbound = createBootCache(packageName, apk);
  await unbound.hydrate({});
  assert.equal(unbound.jit.get(pc, hash), undefined);
  unbound.jit.put(pc, hash, nativeJitUnit(1));
  await unbound.jit.flush();
  unbound.close();

  const [key, valid] = database.records.entries().next().value;
  const badMagic = valid.slice(0), badVersion = valid.slice(0), badWasm = valid.slice(0);
  new DataView(badMagic).setUint32(0, 0, true);
  new DataView(badVersion).setUint32(4, JIT_FORMAT_VERSION + 1, true);
  // The v2 record had an eight-byte header without a runtime ABI.
  const legacy = new Uint8Array(valid.byteLength - 8);
  legacy.set(new Uint8Array(valid, 0, 8));
  new DataView(legacy.buffer).setUint32(4, 2, true);
  legacy.set(new Uint8Array(valid, jitHeaderBytes), 8);
  new Uint8Array(badWasm)[jitHeaderBytes + 20] = 1;
  const duplicate = new Uint8Array(valid.byteLength * 2 - jitHeaderBytes);
  duplicate.set(new Uint8Array(valid));
  duplicate.set(new Uint8Array(valid, jitHeaderBytes), valid.byteLength);
  for (const bad of [badMagic, badVersion, legacy.buffer, badWasm, valid.slice(0, -1), duplicate.buffer]) {
    database.records.set(key, bad);
    const cache = nativeCache();
    await cache.ready;
    assert.equal(cache.stats.jitCacheLoaded, 0);
    assert.equal(cache.jit.get(pc, hash), undefined);
    cache.jit.put(pc, hash, wasm);
    await cache.jit.flush();
    assert.deepEqual(database.records.get(key), valid);
    cache.close();
  }
});

test('JIT writes merge concurrent launches beyond 32 MiB and tolerate quota failures', async t => {
  const database = indexedDb();
  installStorage(t, database, undefined);
  const first = nativeCache();
  const second = nativeCache();
  await Promise.all([first.ready, second.ready]);
  first.jit.put(pc, hash, wasm);
  second.jit.put(pc + 1n, hash, wasm);
  const large = new Uint8Array(32 * 1024 * 1024 + 14);
  large.set(wasm);
  // A custom section with an empty name and a 32 MiB payload.
  large.set([0, 0x81, 0x80, 0x80, 0x10, 0], 8);
  second.jit.put(pc + 2n, hash, large);
  assert.equal(second.jit.get(pc + 2n, hash), large);
  await Promise.all([first.jit.flush(), second.jit.flush()]);
  first.close();
  second.close();
  assert.equal(database.records.size, 1);

  const warm = nativeCache();
  await warm.ready;
  assert.equal(warm.stats.jitCacheLoaded, 3);
  assert.equal(warm.jit.get(pc + 2n, hash).byteLength, large.byteLength);
  database.denyWrites = true;
  warm.jit.put(pc + 3n, hash, wasm);
  await warm.jit.flush();
  assert.deepEqual(warm.jit.get(pc + 3n, hash), wasm);
  warm.close();
  const reloaded = nativeCache();
  await reloaded.ready;
  assert.equal(reloaded.stats.jitCacheLoaded, 3);
  assert.equal(reloaded.jit.get(pc + 3n, hash), undefined);
  reloaded.close();
});

const nativeJitDirectory = 'wa-jit-cache-v1';
const javaJitDirectory = 'wa-java-jit-cache-v1';

test('OPFS loads native slots and packed Wasm directly into the shared worker snapshot', async t => {
  const disk = opfs(), database = indexedDb();
  installStorage(t, database, disk.navigator);
  const options = { nativeWorkers: true };
  const cold = nativeCache(apk, options);
  await cold.hydrate(nativeRuntime());
  const firstHash = (hash & ~7n) | ((7n ^ (hash >> 32n) ^ (pc >> 2n) ^ (pc >> 34n)) & 7n);
  const hashes = Array.from({ length: 4 }, (_, i) => firstHash + 8n * BigInt(i));
  const units = hashes.map((_, i) => nativeJitUnit(i + 1));
  for (const [i, codeHash] of hashes.entries()) cold.jit.put(pc, codeHash, units[i]);
  await cold.jit.flush();
  cold.close();
  assert.equal(disk.syncHandles, 0);
  assert.equal(disk.directories.get(nativeJitDirectory).size, 1);
  const dbReads = database.reads;
  disk.syncReads.length = 0;
  const warm = nativeCache(apk, options);
  const module = nativeRuntime();
  await warm.hydrate(module);
  assert.equal(warm.stats.jitCacheLoaded, units.length);
  assert.equal(database.reads, dbReads);
  assert.equal(disk.syncHandles, 0);
  assert.equal(disk.syncReads.length, 3);
  const [, { buffer: tableBuffer }, { buffer: bytesBuffer }] = disk.syncReads;
  assert(tableBuffer instanceof SharedArrayBuffer);
  assert(bytesBuffer instanceof SharedArrayBuffer);
  assert.equal(bytesBuffer.byteLength, units.reduce((sum, unit) => sum + unit.length, 0));
  const ranges = new Uint32Array(tableBuffer);
  assert.equal(ranges[7 * 6 + 4], 0);
  assert.equal(ranges[7 * 6 + 5], units[0].length);
  const keys = new BigUint64Array(tableBuffer);
  assert.deepEqual([keys[7 * 3 + 1], keys[1], keys[4], keys[7]], hashes);
  warm.jit.connectNativeWorkers(module);
  const bus = { ports: [], units: new Map() };
  module.waDbtNativeBuses.set(1, bus);
  let snapshot;
  bus.ports.push({ addEventListener() {}, postMessage: ([data]) => { snapshot = data; } });
  assert.equal(snapshot.tableBuffer, tableBuffer);
  assert.equal(snapshot.bytesBuffer, bytesBuffer);
  for (const [i, codeHash] of hashes.entries()) {
    const bytes = warm.jit.get(pc, codeHash);
    assert.equal(bytes.buffer, bytesBuffer);
    assert.deepEqual(bytes, units[i]);
  }
  const table = new WebAssembly.Table({ element: 'anyfunc', initial: 1 });
  const worker = { waDbtJit: new Map([[1, { table, svm: { unit_table: table } }]]),
    waDbtNativeBuses: new Map([[1, { units: new Map([[-1n, snapshot]]) }]]) };
  assert.equal(workerJitLookup()(worker, 1, pc, hashes[2], nativeAbi, 1), 1);
  assert.equal(table.get(1)(0), 3n);
  warm.close();
});

test('OPFS native commits reject stale identities and repair damaged slots and payloads', async t => {
  const disk = opfs();
  installStorage(t, undefined, disk.navigator);
  const cold = nativeCache();
  await cold.hydrate(nativeRuntime());
  cold.jit.put(pc, hash, wasm);
  await cold.jit.flush();
  cold.close();
  const files = disk.directories.get(nativeJitDirectory);
  const [file] = files.values();
  const original = file.content.slice();
  const upgraded = createBootCache(packageName, apk);
  await upgraded.hydrate(nativeRuntime(nativeAbi ^ 1n));
  assert.equal(upgraded.jit.get(pc, hash), undefined);
  upgraded.close();

  const changed = apk.slice();
  changed[0] = 1;
  const wrongKey = `${await deriveApkKey(packageName, changed)}.jit`;
  files.set(wrongKey, file);
  const stale = nativeCache(changed);
  await stale.hydrate(nativeRuntime());
  assert.equal(stale.stats.jitCacheLoaded, 0);
  stale.close();
  files.delete(wrongKey);

  const valid = nativeCache();
  await valid.hydrate(nativeRuntime());
  assert.deepEqual(valid.jit.get(pc, hash), wasm);
  valid.close();
  const { at: headerBytes } = disk.syncReads.find(read => read.at > 0);
  for (const damage of [
    bytes => { bytes[0] = 0; return bytes; },
    bytes => { bytes[headerBytes] ^= 1; return bytes; },
    bytes => { bytes[bytes.length - 1] ^= 1; return bytes; },
    bytes => bytes.subarray(0, -1),
  ]) {
    file.content = damage(original.slice());
    const repair = nativeCache();
    await repair.hydrate(nativeRuntime());
    assert.equal(repair.stats.jitCacheLoaded, 0);
    assert.equal(repair.jit.get(pc, hash), undefined);
    assert.equal(disk.syncHandles, 0);
    repair.jit.put(pc, hash, wasm);
    await repair.jit.flush();
    repair.close();
    assert.deepEqual(file.content, original);
    assert.equal(disk.syncHandles, 0);
  }
});

test('OPFS evicts an old native JIT file on quota and can migrate IndexedDB fallback records', async t => {
  const disk = opfs(), database = indexedDb();
  installStorage(t, database, disk.navigator);
  const seed = nativeCache();
  await seed.hydrate(nativeRuntime());
  seed.jit.put(pc, hash, wasm);
  await seed.jit.flush();
  seed.close();
  const older = `${await deriveApkKey(packageName, apk)}.jit`;
  const changed = apk.slice();
  changed[0] = 1;
  const cache = nativeCache(changed);
  await cache.hydrate(nativeRuntime());
  disk.syncWriteFailures = 1;
  cache.jit.put(pc, hash, wasm);
  await cache.jit.flush();
  assert.deepEqual(disk.evicted, [older]);
  assert.equal(disk.syncHandles, 0);
  assert.equal(database.records.size, 0);
  cache.close();

  const fallbackApk = apk.slice();
  fallbackApk[0] = 2;
  disk.denySync = true;
  const fallback = nativeCache(fallbackApk);
  await fallback.hydrate(nativeRuntime());
  fallback.jit.put(pc, hash, wasm);
  await fallback.jit.flush();
  fallback.close();
  assert.equal(database.records.size, 1);
  disk.denySync = false;
  const migration = nativeCache(fallbackApk);
  await migration.hydrate(nativeRuntime());
  assert.deepEqual(migration.jit.get(pc, hash), wasm);
  await migration.jit.flush();
  migration.close();
  const reads = database.reads;
  const migrated = nativeCache(fallbackApk);
  await migrated.hydrate(nativeRuntime());
  assert.deepEqual(migrated.jit.get(pc, hash), wasm);
  assert.equal(database.reads, reads);
  assert.equal(disk.syncHandles, 0);
  migrated.close();
});

test('OPFS Java JIT merges binary methods, checks the classpath and repairs an interrupted commit', async t => {
  const disk = opfs();
  installStorage(t, undefined, disk.navigator);
  const first = createBootCache(packageName, apk, javaOptions);
  const second = createBootCache(packageName, apk, javaOptions);
  const otherDex = `${javaDex}a`;
  first.javaJit.put(javaDex, 9, wasm);
  second.javaJit.put(otherDex, 0x80000002, Uint8Array.of(0xde, 0xad));
  await Promise.all([first.javaJit.flush(), second.javaJit.flush()]);
  first.close();
  second.close();
  assert.equal(disk.directories.get(javaJitDirectory).size, 1);
  assert.equal(disk.syncHandles, 0);
  const warm = createBootCache(packageName, apk, javaOptions);
  const module = {};
  await warm.hydrate(module);
  assert.equal(module.waJavaJitCache, warm.javaJit);
  assert.equal(warm.stats.javaTier1CacheLoaded, 2);
  assert.deepEqual(warm.javaJit.get(javaDex, 9), wasm);
  assert.deepEqual(warm.javaJit.get(otherDex, 0x80000002), Uint8Array.of(0xde, 0xad));
  for (const overrides of [{ abi: 'different runtime' }, { classpath: [apk.subarray(1)] }]) {
    const incompatible = createBootCache(packageName, apk, { javaJit: { ...javaOptions.javaJit, ...overrides } });
    await incompatible.javaJit.ready;
    assert.equal(incompatible.javaJit.get(javaDex, 9), undefined);
    incompatible.close();
  }
  disk.failCommit = true;
  warm.javaJit.put(javaDex, 10, wasm);
  await warm.javaJit.flush();
  warm.close();
  assert.equal(disk.syncHandles, 0);
  disk.failCommit = false;
  const repair = createBootCache(packageName, apk, javaOptions);
  await repair.javaJit.ready;
  assert.equal(repair.stats.javaTier1CacheLoaded, 0);
  repair.javaJit.put(javaDex, 10, wasm);
  await repair.javaJit.flush();
  repair.close();
  const reloaded = createBootCache(packageName, apk, javaOptions);
  await reloaded.javaJit.ready;
  assert.equal(reloaded.stats.javaTier1CacheLoaded, 1);
  assert.deepEqual(reloaded.javaJit.get(javaDex, 10), wasm);
  assert.equal(disk.syncHandles, 0);
  reloaded.close();
});

test('Native and Java JIT use IndexedDB when OPFS quota eviction cannot free space', async t => {
  const disk = opfs(), database = indexedDb();
  installStorage(t, database, disk.navigator);
  const cold = nativeCache(apk, javaOptions);
  await cold.hydrate(nativeRuntime());
  cold.jit.put(pc, hash, wasm);
  cold.javaJit.put(javaDex, 1, wasm);
  disk.syncWriteFailures = 2;
  await cold.flushBoot({});
  cold.close();
  assert.equal(disk.syncHandles, 0);
  assert.equal(database.records.size, 2);
  assert.deepEqual(disk.evicted, []);

  const warm = nativeCache(apk, javaOptions);
  await warm.hydrate(nativeRuntime());
  assert.deepEqual(warm.jit.get(pc, hash), wasm);
  assert.deepEqual(warm.javaJit.get(javaDex, 1), wasm);
  assert.equal(disk.syncHandles, 0);
  warm.close();
});

const dexFiles = [
  [2, Uint8Array.of(100, 101, 120, 10, 48, 51, 57, 0, 0, 1)],
  [3, Uint8Array.of(100, 101, 120, 10, 48, 51, 57, 0, 2, 3, 4)],
];

function loadDex(cache) {
  const heap = new Uint8Array(new SharedArrayBuffer(64));
  assert(cache.dex.begin(dexFiles.length));
  let pointer = 4;
  // Lazy resolution can materialize a later APK shard before an earlier one.
  for (const [index, [number, bytes]] of [...dexFiles.entries()].reverse()) {
    const target = heap.subarray(pointer, pointer + bytes.byteLength);
    const crc = crc32(bytes);
    // ART checks the ZIP CRC and DEX verifier before recording a hit.
    const hit = Boolean(cache.dex.read(index, number, crc, target) && crc32(target.slice()) === crc);
    if (!hit) target.set(bytes);
    assert.deepEqual(target.slice(), bytes);
    cache.dex.record(number, crc, pointer, bytes.byteLength, hit);
    pointer += bytes.byteLength;
  }
  cache.dex.closeReader();
  return { HEAPU8: heap };
}

test('OPFS DEX bundles round-trip and reject a different APK fingerprint', async t => {
  const disk = opfs();
  installStorage(t, undefined, disk.navigator);
  const cold = createBootCache(packageName, apk, { dex: true });
  await cold.ready;
  const module = loadDex(cold);
  assert.equal(cold.stats.dexCacheMisses, 2);
  assert.equal(disk.files.size, 0);
  await cold.flush(module);
  cold.close();
  const [name, file] = disk.files.entries().next().value;
  assert.equal(name, `${await deriveApkKey(packageName, apk)}.dex`);
  const lastUse = file.modified;

  const warm = createBootCache(packageName, apk, { dex: true });
  await warm.ready;
  const restored = loadDex(warm);
  assert.equal(warm.stats.dexCacheHits, 2);
  assert.equal(warm.stats.dexCacheMisses, 0);
  await warm.flush(restored);
  assert(file.modified > lastUse);
  warm.close();

  const differentApk = apk.slice();
  differentApk[differentApk.length - 1] ^= 1;
  const otherName = `${await deriveApkKey(packageName, differentApk)}.dex`;
  // A valid bundle under the wrong filename still has the original key in its header.
  disk.files.set(otherName, file);
  const changed = createBootCache(packageName, differentApk, { dex: true });
  await changed.ready;
  loadDex(changed);
  assert.equal(changed.stats.dexCacheHits, 0);
  assert.equal(changed.stats.dexCacheMisses, 2);
  changed.close();
});

test('OPFS saves DEX shards that materialize after the first frame', async t => {
  const disk = opfs();
  installStorage(t, undefined, disk.navigator);
  const cache = createBootCache(packageName, apk, { dex: true });
  t.after(() => cache.close());
  await cache.ready;

  const module = {};
  cache.scheduleFlush(module);
  await new Promise(resolve => setTimeout(resolve, 0));
  assert.equal(disk.files.size, 0);

  Object.assign(module, loadDex(cache));
  cache.scheduleFlush(module);
  await new Promise(resolve => setImmediate(resolve));
  const warm = createBootCache(packageName, apk, { dex: true });
  t.after(() => warm.close());
  await warm.ready;
  loadDex(warm);
  assert.equal(warm.stats.dexCacheHits, dexFiles.length);
});

test('OPFS DEX cache falls back and repairs corrupt headers, entry tables and payloads', async t => {
  const disk = opfs();
  installStorage(t, undefined, disk.navigator);
  const cold = createBootCache(packageName, apk, { dex: true });
  await cold.ready;
  await cold.flush(loadDex(cold));
  cold.close();
  const file = disk.files.values().next().value;
  const valid = file.content.slice();
  for (const offset of [0, 8, 12, 92, 96, valid.byteLength - 1, undefined]) {
    file.content = offset === undefined ? valid.slice(0, -1) : valid.slice();
    if (offset !== undefined) file.content[offset] ^= 0xff;
    const corrupt = createBootCache(packageName, apk, { dex: true });
    await corrupt.ready;
    const module = loadDex(corrupt);
    assert(corrupt.stats.dexCacheMisses > 0);
    await corrupt.flush(module);
    corrupt.close();
    const healed = createBootCache(packageName, apk, { dex: true });
    await healed.ready;
    loadDex(healed);
    assert.equal(healed.stats.dexCacheHits, 2);
    healed.close();
  }
});

test('OPFS evicts the least recently used bundle only when a write reaches quota', async t => {
  const disk = opfs();
  installStorage(t, undefined, disk.navigator);
  const seeded = createBootCache(packageName, apk, { dex: true });
  await seeded.ready;
  await seeded.flush(loadDex(seeded));
  seeded.close();
  disk.files.clear();
  const oldNames = ['a', 'b', 'c'].map(letter => `${letter.repeat(64)}.dex`);
  for (const [index, name] of oldNames.entries())
    disk.files.set(name, { kind: 'file', getFile: async () => ({ size: 300 * 1024 * 1024, lastModified: index }) });
  disk.writeFailures = 1;
  const cache = createBootCache(packageName, apk, { dex: true });
  await cache.ready;
  await cache.flush(loadDex(cache));
  cache.close();
  assert.deepEqual(disk.evicted, oldNames.slice(0, 1));
  assert.equal(disk.aborted, 1);
  assert.equal(disk.files.size, oldNames.length);
  const warm = createBootCache(packageName, apk, { dex: true });
  await warm.ready;
  loadDex(warm);
  assert.equal(warm.stats.dexCacheHits, 2);
  warm.close();
});

test('absent and denied browser storage both allow boot', async t => {
  installStorage(t, undefined, undefined);
  const absent = createBootCache(packageName, apk, { dex: true });
  await absent.ready;
  await absent.flush();
  assert.equal(absent.jit, undefined);
  assert.equal(absent.dex, undefined);
  absent.close();

  const deny = () => { throw new DOMException('Storage disabled', 'SecurityError'); };
  Object.defineProperty(globalThis, 'indexedDB', { configurable: true, value: { open: deny } });
  Object.defineProperty(globalThis, 'navigator', { configurable: true,
    value: { storage: { getDirectory: deny } } });
  const denied = createBootCache(packageName, apk, { dex: true });
  await denied.ready;
  denied.jit.put(pc, hash, wasm);
  await denied.flush(loadDex(denied));
  assert.equal(denied.stats.jitCacheLoaded, 0);
  assert.equal(denied.stats.dexCacheMisses, 2);
  denied.close();
});

function appModule(t) {
  const root = fs.mkdtempSync(join(tmpdir(), 'wa-app-data-'));
  t.after(() => fs.rmSync(root, { recursive: true, force: true }));
  const at = path => join(root, path);
  const node = path => {
    const stat = fs.lstatSync(at(path), { throwIfNoEntry: false });
    return stat && { path, mode: stat.mode };
  };
  const FS = {
    analyzePath: path => ({ object: node(path) }),
    lookupPath: path => ({ path, node: node(path) }),
    getPath: entry => entry.path,
    isDir: mode => (mode & 0o170000) === 0o040000,
    isFile: mode => (mode & 0o170000) === 0o100000,
    mkdirTree(path) {
      let directory = '';
      for (const part of path.split('/').filter(Boolean)) {
        directory += `/${part}`;
        if (!node(directory)) this.mknod(directory, 0o040755);
      }
    },
    mknod(path, mode) {
      if (this.isDir(mode)) fs.mkdirSync(at(path));
      else fs.writeFileSync(at(path), '');
      return node(path);
    },
    readdir: path => ['.', '..', ...fs.readdirSync(at(path))],
    lstat: path => fs.lstatSync(at(path)),
    readFile: path => new Uint8Array(fs.readFileSync(at(path))),
    writeFile(path, data) {
      const entry = node(path) ?? this.mknod(path, 0o100644);
      this.write({ node: entry }, data);
    },
    write(stream, data) {
      fs.writeFileSync(at(stream.node.path), data);
      return Buffer.byteLength(data);
    },
    doSetAttr(_stream, entry, { mode, atime, mtime }) {
      if (mode !== undefined) fs.chmodSync(at(entry.path), mode);
      if (mtime !== undefined) fs.utimesSync(at(entry.path), new Date(atime), new Date(mtime));
    },
    chmod(path, mode) { this.doSetAttr(null, node(path), { mode }); },
    utime(path, atime, mtime) { this.doSetAttr(null, node(path), { atime, mtime }); },
    unlink: path => fs.unlinkSync(at(path)),
    rmdir: path => fs.rmdirSync(at(path)),
    rename: (before, after) => fs.renameSync(at(before), at(after)),
    symlink: (target, path) => fs.symlinkSync(at(target), at(path)),
  };
  return { FS };
}

test('OPFS app data restores private files and permissions across APK updates', async t => {
  const storage = opfs();
  installStorage(t, undefined, storage.navigator);
  const path = `/data/user/0/${packageName}`;
  const cold = createBootCache(packageName, apk, { appData: true });
  const module = appModule(t);
  const { FS } = module;
  await cold.hydrate(module);
  assert.equal(cold.stats.appDataRestoredFiles, 0);
  for (const directory of ['shared_prefs', 'files/keva', 'files/empty', 'cache', 'code_cache'])
    FS.mkdirTree(`${path}/${directory}`);
  const preference = `${path}/shared_prefs/settings.xml`;
  const payload = '<map><boolean name="consent" value="true" /></map>';
  FS.writeFile(preference, payload);
  FS.chmod(preference, 0o600);
  FS.utime(preference, 1_700_000_000_000, 1_700_000_000_000);
  FS.writeFile(`${path}/cache/frame`, 'temp');
  FS.writeFile(`${path}/code_cache/run`, 'temp');
  FS.symlink(preference, `${path}/files/alias`);
  module._wa_system_app_sync_data = () => FS.writeFile(`${path}/files/keva/config`, 'native bytes');

  storage.writeFailures = 1;
  await cold.flush(module);
  assert.equal(cold.stats.appDataErrors, 1);
  await cold.flush(module);
  assert.equal(cold.stats.appDataFlushes, 1);
  cold.close();

  const warm = createBootCache(packageName, apk.subarray(0, -1), { appData: true });
  const next = appModule(t);
  const mkdirTree = t.mock.method(next.FS, 'mkdirTree');
  await warm.hydrate(next);
  assert.equal(mkdirTree.mock.callCount(), 4);
  assert.equal(new Set(mkdirTree.mock.calls.map(call => call.arguments[0])).size, 4);
  assert.equal(warm.stats.appDataRestoredFiles, 2);
  assert.equal(new TextDecoder().decode(next.FS.readFile(preference)), payload);
  assert.equal(new TextDecoder().decode(next.FS.readFile(`${path}/files/keva/config`)), 'native bytes');
  assert.equal(next.FS.lstat(preference).mode & 0o777, 0o600);
  assert.equal(next.FS.lstat(preference).mtimeMs, 1_700_000_000_000);
  assert.deepEqual(next.FS.readdir(`${path}/files`).sort(), ['.', '..', 'empty', 'keva']);
  assert.deepEqual(next.FS.readdir(path).sort(), ['.', '..', 'files', 'shared_prefs']);
  await warm.flush(next);
  assert.equal(warm.stats.appDataFlushes, 0);
  const revised = next.FS.readFile(preference);
  revised[revised.length - 1] ^= 1;
  next.FS.writeFile(preference, revised);
  next.FS.utime(preference, 1_700_000_000_000, 1_700_000_000_000);
  await warm.flush(next);
  assert.equal(warm.stats.appDataFlushes, 1);

  const other = createBootCache('org.wasmandroid.other', apk, { appData: true });
  await other.hydrate(appModule(t));
  assert.equal(other.stats.appDataRestoredFiles, 0);
  warm.close();
  other.close();
});

test('AppDataCache stores a 6 MiB SQLite file in chunks and restores every byte', async t => {
  const disk = opfs();
  const permission = Promise.withResolvers();
  const { storage, locks } = disk.navigator;
  storage.persist = t.mock.fn(() => permission.promise);
  const stats = { appDataRestoredFiles: 0, appDataRestoredBytes: 0, appDataErrors: 0, appDataFlushes: 0 };
  const cold = new AppDataCache(storage, locks, packageName, stats);
  const module = appModule(t);
  await cold.hydrate(module);
  const directory = `/data/user/0/${packageName}/databases`;
  const path = `${directory}/messages.db`;
  const bytes = new Uint8Array(6 * 1024 * 1024 + 31);
  for (let i = 0; i < bytes.length; ++i) bytes[i] = (i ^ (i >>> 11)) & 0xff;
  module.FS.mkdirTree(directory);
  module.FS.writeFile(path, bytes);
  await cold.flush(module, { required: true });
  assert(disk.writeSizes.length > 6);
  assert(disk.writeSizes.every(size => size <= 1024 * 1024));
  cold.close();

  // The browser can deny persistence after the first checkpoint.
  permission.reject(new DOMException('Persistence denied', 'NotAllowedError'));
  const warm = new AppDataCache(storage, locks, packageName, stats);
  const next = appModule(t);
  await warm.hydrate(next);
  assert.deepEqual(next.FS.readFile(path), bytes);
  assert.equal(stats.appDataRestoredBytes, bytes.length);
  assert.equal(stats.appDataErrors, 0);
  assert.equal(storage.persist.mock.callCount(), 1);

  next.FS.writeFile(path, Uint8Array.of(1));
  const lstat = next.FS.lstat;
  next.FS.lstat = function (name) {
    const stat = lstat.call(this, name);
    return name === path ? { ...stat, size: 64 * 1024 * 1024 + 1 } : stat;
  };
  await warm.flush(next, { required: true });
  assert.equal(stats.appDataErrors, 1);
  const stored = disk.directories.get('wa-app-data-v1').get(`${packageName}.bin`);
  const entries = await readAppDataArchive(await stored.getFile(), true);
  assert.deepEqual(entries.get('databases/messages.db').data, bytes);
  warm.close();
});

const frameworkClasses = fileURLToPath(new URL('../../build-host/runtime/android_system/upstream-framework/' +
  'aosp17_upstream_framework_classes.jar', import.meta.url));

test('EmbeddedCookieManager scopes, expires, removes, and persists cookies', {
  skip: !fs.existsSync(frameworkClasses) && 'Build the host framework classes to run the Java cookie test',
  timeout: 20_000,
}, async t => {
  const temp = fs.mkdtempSync(join(tmpdir(), 'wa-cookie-jar-'));
  t.after(() => fs.rmSync(temp, { recursive: true, force: true }));
  const sources = {
    ActivityThread: `package android.app;
      public class ActivityThread {
        public static Application currentApplication() { return new Application(); }
      }`,
    Application: `package android.app;
      public class Application {
        public java.io.File getFilesDir() { return new java.io.File(System.getProperty("cookie.dir")); }
      }`,
    Handler: `package android.os;
      public class Handler {
        public Handler(Looper looper) {}
        public boolean post(Runnable task) { Looper.callbacks.add(task); return true; }
      }`,
    Looper: `package android.os;
      public class Looper {
        public static final java.util.List<Runnable> callbacks = new java.util.ArrayList<>();
        public static Looper myLooper() { return new Looper(); }
      }`,
    AtomicFile: `package android.util;
      import java.io.*;
      public class AtomicFile {
        private final File file;
        public AtomicFile(File file) { this.file = file; }
        public FileInputStream openRead() throws IOException { return new FileInputStream(file); }
        public FileOutputStream startWrite() throws IOException { return new FileOutputStream(file); }
        public void finishWrite(FileOutputStream stream) { try { stream.close(); } catch (IOException e) { throw new Error(e); } }
        public void failWrite(FileOutputStream stream) { finishWrite(stream); }
        public void delete() { file.delete(); }
      }`,
    CheckCookies: `import android.webkit.CookieManager;
      import android.os.Looper;
      public class CheckCookies {
        static void eq(Object actual, Object expected) {
          if (!java.util.Objects.equals(actual, expected)) throw new AssertionError(actual + " != " + expected);
        }
        static void callback(java.util.List<Boolean> values, boolean expected) {
          eq(values.size(), 0);
          eq(Looper.callbacks.size(), 1);
          Looper.callbacks.remove(0).run();
          eq(values.remove(0), expected);
        }
        public static void main(String[] args) {
          var jar = CookieManager.getInstance();
          String root = "https://api.example.com/", settings = root + "app/settings";
          var values = new java.util.ArrayList<Boolean>();
          if (args[0].equals("restore")) {
            eq(jar.getCookie(settings), "saved=yes");
            jar.removeAllCookies(values::add);
            callback(values, true);
            jar.flush();
            return;
          }
          eq(jar.hasCookies(), false);
          if (args[0].equals("empty")) return;
          jar.setCookie(settings, "session=one", values::add);
          callback(values, true);
          jar.setCookie(settings, "saved=yes; Domain=.example.com; Path=/; Secure; Max-Age=3600");
          eq(jar.getCookie(settings), "session=one; saved=yes");
          eq(jar.getCookie("https://cdn.example.com/app/settings"), "saved=yes");
          eq(jar.getCookie(root + "application"), "saved=yes");
          eq(jar.getCookie("http://api.example.com/app/settings"), "session=one");
          jar.setCookie("http://api.example.com/app/settings", "saved=no; Domain=example.com; Path=/", values::add);
          callback(values, false);
          eq(jar.getCookie("https://otherexample.com/app/settings"), null);
          jar.setCookie(settings, "malicious=yes; Domain=otherexample.com", values::add);
          callback(values, false);
          jar.setCookie(settings, "malicious=yes; Domain=com", values::add);
          callback(values, false);
          jar.setCookie(root, "old=yes; Expires=Thu, 01 Jan 1970 00:00:00 GMT");
          jar.setCookie(root, "gone=yes; Max-Age=0; Expires=Tue, 01 Jan 2036 00:00:00 GMT");
          eq(jar.getCookie(root), "saved=yes");
          jar.removeSessionCookies(values::add);
          callback(values, true);
          jar.removeSessionCookies(values::add);
          callback(values, false);
          eq(jar.getCookie(settings), "saved=yes");
          jar.setCookie(root, "temporary=yes");
          jar.flush();
        }
      }`,
  };
  const files = Object.entries(sources).map(([name, source]) => {
    const file = join(temp, `${name}.java`);
    fs.writeFileSync(file, source);
    return file;
  });
  const run = promisify(execFile);
  await run('javac', ['-cp', frameworkClasses, '-d', temp, ...files]);
  for (const mode of ['save', 'restore', 'empty']) {
    await run('java', [`-Dcookie.dir=${temp}`, '-cp', `${temp}:${frameworkClasses}`, 'CheckCookies', mode]);
  }
});

async function seedAppData(storage, entries) {
  const manifest = new TextEncoder().encode(JSON.stringify(entries.map(([name, data, mode, time]) =>
    [name, data?.byteLength ?? -1, mode, time])));
  const header = new Uint8Array(4);
  new DataView(header.buffer).setUint32(0, manifest.byteLength, true);
  const directory = await (await storage.navigator.storage.getDirectory())
    .getDirectoryHandle('wa-app-data-v1', { create: true });
  const handle = await directory.getFileHandle(`${packageName}.bin`, { create: true });
  const output = await handle.createWritable();
  await output.write(new Blob([header, manifest, ...entries.flatMap(([, data]) => data === null ? [] : [data])]));
  await output.close();
  return handle;
}

test('MEMFS hydration shares archive bytes until writes and restores metadata using one lookup per directory', async t => {
  const storage = opfs();
  installStorage(t, undefined, storage.navigator);
  const root = `/data/user/0/${packageName}`;
  const modified = 1_700_000_000_000;
  const files = Array.from({ length: 96 }, (_, i) =>
    [`files/keva/file-${i}`, Uint8Array.of(i, 255 - i), 0o600 + i % 2, modified + i]);
  files.push(['files/truncated', new Uint8Array(), 0o400, modified], ['top', Uint8Array.of(48), 0o640, modified]);
  // A concurrent archive merge can leave the directories after their children.
  const entries = [...files, ['files/keva', null, 0o500, modified - 1],
    ['files', null, 0o550, modified - 2], ['files/empty', null, 0o700, modified - 3]];
  const handle = await seedAppData(storage, entries);

  const mount = { type: {} };
  const streamOps = { write({ node }, buffer, offset, length, position) {
    node.contents.set(buffer.subarray(offset, offset + length), position);
    return length;
  } };
  const operations = { mknod(dir, name, mode) {
    assert(!Object.hasOwn(dir.contents, name));
    assert.equal(FS.nodePermissions(dir, 'wx'), 0);
    dir.mtime = 0;
    const node = { mount, node_ops: operations, stream_ops: streamOps, mode, mtime: 0, path: `${dir.path}/${name}`,
      contents: FS.isDir(mode) ? {} : new Uint8Array(), usedBytes: 0 };
    return dir.contents[name] = node;
  } };
  const find = path => path.split('/').filter(Boolean).reduce((dir, name) => dir.contents[name], FS.root);
  const FS = {
    root: { mount, mode: 0o40777, contents: {}, path: '' },
    isDir: mode => (mode & 0o170000) === 0o040000,
    isFile: mode => (mode & 0o170000) === 0o100000,
    nodePermissions: (node, perms) => Number(perms.includes('w') && !(node.mode & 0o222) ||
      perms.includes('x') && !(node.mode & 0o111)),
    lookupPath: t.mock.fn(path => ({ node: find(path) })),
    mkdirTree: t.mock.fn(path => {
      let dir = FS.root;
      for (const name of path.split('/').filter(Boolean))
        dir = dir.contents[name] ?? operations.mknod(dir, name, 0o40777);
    }),
    writeFile: t.mock.fn(), chmod: t.mock.fn(), utime: t.mock.fn(),
    getPath: node => node.path,
    analyzePath: path => ({ object: find(path) }),
    lstat(path) {
      const { mode, usedBytes, mtime } = find(path);
      return { mode, size: usedBytes, mtime: new Date(mtime) };
    },
    readFile: t.mock.fn(path => find(path).contents.slice()),
    write: (stream, ...args) => streamOps.write(stream, ...args),
  };
  FS.mkdirTree(`${root}/files`);
  const existing = operations.mknod(find(`${root}/files`), 'truncated', 0o104644);
  existing.contents = Uint8Array.of(1, 2, 3);
  existing.usedBytes = existing.contents.byteLength;
  FS.mkdirTree.mock.resetCalls();

  const cache = createBootCache(packageName, apk, { appData: true });
  t.after(() => cache.close());
  await cache.hydrate({ FS });
  const expectedDirectories = [root, `${root}/files`, `${root}/files/empty`, `${root}/files/keva`].sort();
  const paths = method => method.mock.calls.map(call => call.arguments[0]).sort();
  assert.deepEqual(paths(FS.mkdirTree), expectedDirectories);
  assert.deepEqual(paths(FS.lookupPath), expectedDirectories);
  for (const method of [FS.writeFile, FS.chmod, FS.utime]) assert.equal(method.mock.callCount(), 0);
  assert.equal(cache.stats.appDataRestoredFiles, files.length);
  assert.equal(cache.stats.appDataRestoredBytes, 193);
  for (const [name, data, mode, time] of entries) {
    const node = find(`${root}/${name}`);
    assert.equal(node.mode, (data === null ? 0o040000 : 0o100000) | mode);
    assert.equal(node.atime, time);
    assert.equal(node.mtime, time);
    if (data !== null) {
      assert.equal(node.usedBytes, data.byteLength);
      assert.deepEqual(node.contents, data);
    }
  }
  assert.equal(find(`${root}/files/truncated`), existing);
  assert.deepEqual(Object.keys(find(`${root}/files/empty`).contents), []);
  const first = find(`${root}/files/keva/file-0`), second = find(`${root}/files/keva/file-1`);
  const baseline = first.contents;
  assert.equal(baseline.buffer, second.contents.buffer);
  assert.equal(baseline.byteOffset + baseline.byteLength, second.contents.byteOffset);
  await cache.flushAppData({ FS });
  assert.equal(cache.stats.appDataFlushes, 0);
  assert.equal(FS.readFile.mock.callCount(), 0);

  // Keep size and mtime identical so dirty detection must compare the bytes.
  assert.equal(FS.write({ node: first }, Uint8Array.of(22), 0, 1, 0), 1);
  assert.notEqual(first.contents.buffer, baseline.buffer);
  assert.deepEqual(baseline, Uint8Array.of(0, 255));
  await cache.flushAppData({ FS });
  assert.equal(cache.stats.appDataFlushes, 1);
  assert.deepEqual(FS.readFile.mock.calls.map(call => call.arguments[0]), [first.path]);
  const saved = await readAppDataArchive(await handle.getFile(), true);
  assert.deepEqual(saved.get('files/keva/file-0').data, Uint8Array.of(22, 255));
  assert.deepEqual(saved.get('files/keva/file-1').data, Uint8Array.of(1, 254));
});

const largeSystem = new URL('../../build-wasm/android_system_large.mjs', import.meta.url);

test('restoring a large app archive batches adjacent files and reads large files separately', async () => {
  const mib = 1024 * 1024;
  const files = Array.from({ length: 20 }, (_, i) => {
    const bytes = new Uint8Array(mib);
    bytes[0] = i;
    bytes[mib - 1] = 255 - i;
    return [`file-${i}`, bytes, 0o600, i];
  });
  const large = new Uint8Array(17 * mib);
  large.set([42], large.length - 1);
  const handle = await seedAppData(opfs(), [
    ...files, ['large', large, 0o640, 20], ['tail', Uint8Array.of(7), 0o600, 21],
  ]);
  const archive = await handle.getFile();
  const slice = archive.slice.bind(archive);
  const reads = [];
  archive.slice = (start, end) => {
    reads.push(end - start);
    return slice(start, end);
  };

  const restored = await readAppDataArchive(archive, true);
  assert.deepEqual(reads.slice(2), [16 * mib, 4 * mib, large.length, 1]);
  assert.equal(restored.get('file-0').data.buffer, restored.get('file-15').data.buffer);
  assert.notEqual(restored.get('file-15').data.buffer, restored.get('file-16').data.buffer);
  for (const [path, bytes, mode, modified] of files) {
    assert.deepEqual(restored.get(path), { data: bytes, mode, modified });
  }
  assert.equal(restored.get('large').data.at(-1), 42);
  assert.deepEqual(restored.get('tail').data, Uint8Array.of(7));
});

test('app data commits reuse archive ranges and preference reads slice only selected files', async t => {
  const storage = opfs();
  installStorage(t, undefined, storage.navigator);
  const { locks } = storage.navigator;
  const root = await storage.navigator.storage.getDirectory();
  const name = `${packageName}.bin`;
  const payloads = Array.from({ length: 96 }, (_, i) => Uint8Array.of(i, 0xff));
  const paths = payloads.map((_, i) => `files/keva-${i}.blk`);
  const initial = [['files', { mode: 0o700, modified: 1, data: null }],
    ...paths.map((path, i) => [path, { mode: 0o600, modified: 1, data: payloads[i] }])];
  const entries = new Map(initial);
  await saveAppDataArchive({ root, name, entries, removed: new Set(), changed: initial }, locks);

  const handle = storage.directories.get('wa-app-data-v1').get(name);
  const getFile = handle.getFile;
  const slices = [];
  t.mock.method(handle, 'getFile', async () => {
    const file = await getFile();
    const slice = file.slice.bind(file);
    file.slice = (start, end) => {
      slices.push([start, end]);
      return slice(start, end);
    };
    return file;
  });
  const path = paths[34];
  const change = { mode: 0o600, modified: 2, data: Uint8Array.of(0x53, 0x48, 0x56) };
  await saveAppDataArchive({ root, name, entries, removed: new Set(), changed: [[path, change]] }, locks);
  // A manifest and two contiguous ranges suffice even with many files.
  assert.equal(slices.length, 4);
  slices.length = 0;
  const selected = await inspectSavedAppData(packageName, data => data, name => name === path);
  assert.deepEqual([...selected.keys()], [path]);
  assert.equal(selected.get(path).modified, 2);
  assert.deepEqual(new Uint8Array(await selected.get(path).data.arrayBuffer()), change.data);
  assert.equal(slices.length, 3);

  const restored = await readAppDataArchive(await getFile(), true);
  assert.equal(restored.size, entries.size);
  for (const [i, entry] of paths.entries())
    assert.deepEqual(restored.get(entry).data, entry === path ? change.data : payloads[i]);
});

test('compiled MEMFS preserves the app data archive through filesystem and mmap writes', {
  skip: !fs.existsSync(largeSystem) && 'Build android_system_large to run this test',
}, async t => {
  const storage = opfs();
  installStorage(t, undefined, storage.navigator);
  const { default: createSystem } = await import(largeSystem.href);
  const worker = Object.getOwnPropertyDescriptor(globalThis, 'Worker');
  const module = await createSystem().finally(() => {
    // Emscripten installs worker_threads.Worker for pthreads in Node.
    if (worker) Object.defineProperty(globalThis, 'Worker', worker);
    else delete globalThis.Worker;
  });
  const abi = module._wa_dbt_jit_cache_abi();
  assert.equal(typeof abi, 'bigint');
  assert.equal(module._wa_dbt_jit_cache_abi(), abi);
  const { FS } = module;
  const root = `/data/user/0/${packageName}`;
  const time = 1_700_000_000_000;
  const size = 4 * 1024 * 1024;
  const large = new Uint8Array(size);
  large[0] = 17;
  large[size - 1] = 42;
  const bytes = Uint8Array.of(1, 2, 3, 4);
  const handle = await seedAppData(storage, [
    ['large', large, 0o640, time], ['append', bytes, 0o600, time], ['truncate', bytes, 0o600, time],
    ['map', bytes, 0o600, time], ['stable', bytes, 0o600, time],
  ]);
  const cache = createBootCache(packageName, apk, { appData: true });
  t.after(() => cache.close());
  await cache.hydrate(module);
  const contents = name => FS.lookupPath(`${root}/${name}`).node.contents;
  const saved = contents('large');
  assert.equal(saved.buffer, contents('map').buffer);
  assert.notEqual(saved.buffer, module.HEAPU8.buffer);
  assert.equal(saved.byteLength, size);
  assert.equal(saved[0], 17);
  assert.equal(saved[size - 1], 42);
  assert.deepEqual(FS.readFile(`${root}/large`), large);
  const stat = FS.stat(`${root}/large`);
  assert.equal(stat.size, size);
  assert.equal(stat.mode & 0o777, 0o640);
  assert.equal(stat.mtime.getTime(), time);
  const originalArchive = handle.modified;
  FS.utime(`${root}/stable`, time, time);
  await cache.flushAppData(module, { required: true });
  assert.equal(handle.modified, originalArchive);

  const stream = FS.open(`${root}/large`, 'r+');
  FS.rename(`${root}/large`, `${root}/renamed`);
  assert.equal(FS.write(stream, Uint8Array.of(99), 0, 1, 0), 1);
  FS.close(stream);
  FS.utime(`${root}/renamed`, time, time);
  assert.equal(saved[0], 17);
  assert.notEqual(contents('renamed').buffer, saved.buffer);
  FS.writeFile(`${root}/append`, Uint8Array.of(5), { flags: 'a' });
  FS.truncate(`${root}/truncate`, 2);

  const mapped = FS.open(`${root}/map`, 'r+');
  const archiveView = contents('map');
  const { ptr, allocated } = FS.mmap(mapped, bytes.length, 0, 3, 1);
  assert(allocated);
  const mapping = module.HEAPU8.subarray(ptr, ptr + bytes.length);
  assert.deepEqual(mapping, bytes);
  mapping[1] = 101;
  assert.equal(contents('map'), archiveView);
  assert.deepEqual(archiveView, bytes);
  FS.msync(mapped, mapping, 0, mapping.length, 1);
  FS.close(mapped);
  module._free(ptr);
  FS.utime(`${root}/map`, time, time);
  assert.deepEqual(archiveView, bytes);
  assert.notEqual(contents('map').buffer, archiveView.buffer);

  const privateFile = FS.open(`${root}/stable`, 'r');
  const privateMapping = FS.mmap(privateFile, bytes.length, 0, 3, 2);
  assert(privateMapping.allocated);
  module.HEAPU8[privateMapping.ptr] = 102;
  module._free(privateMapping.ptr);
  FS.close(privateFile);
  assert.deepEqual(contents('stable'), bytes);

  const reads = t.mock.method(FS, 'readFile');
  await cache.flushAppData(module, { required: true });
  assert.equal(cache.stats.appDataFlushes, 1);
  assert.deepEqual(reads.mock.calls.map(call => call.arguments[0]).sort(),
    ['append', 'map', 'renamed', 'truncate'].map(name => `${root}/${name}`));
  const restored = await readAppDataArchive(await handle.getFile(), true);
  assert(!restored.has('large'));
  large[0] = 99;
  assert.deepEqual(restored.get('renamed').data, large);
  assert.deepEqual(restored.get('append').data, Uint8Array.of(1, 2, 3, 4, 5));
  assert.deepEqual(restored.get('truncate').data, bytes.subarray(0, 2));
  assert.deepEqual(restored.get('map').data, Uint8Array.of(1, 101, 3, 4));
  assert.deepEqual(restored.get('stable').data, bytes);
  assert.equal(contents('stable').buffer, saved.buffer);
  await cache.flushAppData(module, { required: true });
  assert.equal(cache.stats.appDataFlushes, 1);
});

test('OPFS app data merges concurrent saves and preserves guest deletions', async t => {
  installStorage(t, undefined, opfs().navigator);
  const path = `/data/user/0/${packageName}`;
  const start = async () => {
    const cache = createBootCache(packageName, apk, { appData: true });
    const module = appModule(t);
    await cache.hydrate(module);
    t.after(() => cache.close());
    return { cache, module, FS: module.FS };
  };
  const first = await start();
  first.FS.mkdirTree(path);
  first.FS.writeFile(`${path}/old`, 'old');
  await first.cache.flush(first.module);
  const second = await start();
  first.FS.unlink(`${path}/old`);
  first.FS.writeFile(`${path}/first`, 'one');
  second.FS.writeFile(`${path}/second`, 'two');
  await Promise.all([first.cache.flush(first.module), second.cache.flush(second.module)]);
  const warm = await start();
  assert.equal(warm.cache.stats.appDataRestoredFiles, 2);
  assert.deepEqual(warm.FS.readdir(path).sort(), ['.', '..', 'first', 'second']);
});

test('AppData publishes pending MEMFS writes before collecting dirty paths', async t => {
  const storage = opfs();
  installStorage(t, undefined, storage.navigator);
  const root = `/data/user/0/${packageName}`;
  const handle = await seedAppData(storage, [
    ['shared_prefs', null, 0o700, 1_000], ['shared_prefs/state', Uint8Array.of(1), 0o600, 1_000],
    ['log', Uint8Array.of(2), 0o600, 1_000],
  ]);
  const cache = createBootCache(packageName, apk, { appData: true });
  t.after(() => cache.close());
  const module = appModule(t);
  const { FS } = module;
  const write = FS.write;
  await cache.hydrate(module);

  let mapped = false;
  let drained = false;
  module._wa_system_app_sync_preferences = () => { mapped = true; };
  module.waFlushMemfsWrites = () => {
    assert(mapped);
    if (drained) return;
    drained = true;
    for (const [path, byte] of [['shared_prefs/state', 3], ['log', 4]]) {
      const { node } = FS.lookupPath(`${root}/${path}`);
      write({ node }, Uint8Array.of(byte));
      FS.doSetAttr(null, node, { atime: 1_000, mtime: 1_000 });
    }
  };
  await cache.flushAppData(module, { preferencesOnly: true, required: true });
  let saved = await readAppDataArchive(await handle.getFile(), true);
  assert.deepEqual(saved.get('shared_prefs/state').data, Uint8Array.of(3));
  assert.deepEqual(saved.get('log').data, Uint8Array.of(2));
  await cache.flushAppData(module, { required: true });
  saved = await readAppDataArchive(await handle.getFile(), true);
  assert.deepEqual(saved.get('log').data, Uint8Array.of(4));
});

test('AppData observes an mmap preference ahead of a blocked archive commit', async t => {
  const storage = opfs();
  const stats = { appDataFlushes: 0, appDataErrors: 0 };
  const { locks } = storage.navigator;
  const cache = new AppDataCache(storage.navigator.storage, locks, packageName, stats);
  t.after(() => cache.close());
  const module = appModule(t);
  const name = 'files/keva/repo/rate.blk';
  const path = `/data/user/0/${packageName}/${name}`;
  const other = `/data/user/0/${packageName}/shared_prefs/other.xml`;
  const observations = [];
  await cache.hydrate(module, {
    includes: file => file === name,
    onChange(entries, restored) {
      observations.push([restored, entries.get(name)?.data && new TextDecoder().decode(entries.get(name).data)]);
    },
  });
  module.FS.mkdirTree(path.slice(0, path.lastIndexOf('/')));
  module._wa_system_app_sync_preferences = () => {
    assert.equal(module.waAppDataIsPreference(path), true);
    assert.equal(module.waAppDataIsPreference(other), false);
    module.FS.writeFile(path, 'preference written by the guest');
  };
  const release = Promise.withResolvers();
  const archiveLock = locks.request(`wa-app-data-v1/${packageName}.bin`, {}, () => release.promise);
  try {
    cache.pollWatchedFiles(module);
    assert.deepEqual(observations, [[true, undefined], [false, 'preference written by the guest']]);
    assert.equal(stats.appDataFlushes, 0);
    assert.equal(storage.directories.has('wa-app-data-v1'), false);
    assert.equal(module.waAppDataIsPreference(other), true);
    delete module._wa_system_app_sync_preferences;
    cache.pollWatchedFiles(module);
    assert.equal(observations.length, 2, 'An unchanged file must not be read again');
    const checkpoint = cache.flush(module, { required: true });
    release.resolve();
    await checkpoint;
    assert.equal(stats.appDataFlushes, 1);
    const archive = storage.directories.get('wa-app-data-v1').get(`${packageName}.bin`);
    const files = await readAppDataArchive(await archive.getFile(), true);
    assert.equal(new TextDecoder().decode(files.get(name).data), observations[1][1]);
    module.FS.unlink(path);
    cache.pollWatchedFiles(module);
    assert.deepEqual(observations[2], [false, undefined]);
  } finally {
    release.resolve();
    await archiveLock;
  }
});

test('A required app-data checkpoint reports unavailable storage', async t => {
  const storage = { async getDirectory() { throw new Error('Storage denied'); } };
  const stats = { appDataFlushes: 0, appDataErrors: 0 };
  const cache = new AppDataCache(storage, undefined, packageName, stats);
  t.after(() => cache.close());
  const module = appModule(t);
  await cache.hydrate(module);
  await assert.rejects(cache.flush(module, { required: true }), /App data storage is unavailable/);
  assert.equal(stats.appDataFlushes, 0);
  assert.equal(stats.appDataErrors, 1);
});

test('App-data restoration gives an in-flight JIT preload time to finish', { timeout: 5_000 }, async t => {
  const storage = opfs();
  installStorage(t, undefined, storage.navigator);
  const options = { appData: true };
  const module = Object.assign(appModule(t), nativeRuntime());
  const cold = createBootCache(packageName, apk, options);
  await cold.hydrate(module);
  const root = `/data/user/0/${packageName}`;
  module.FS.mkdirTree(root);
  module.FS.writeFile(`${root}/data`, 'saved');
  cold.jit.put(pc, hash, wasm);
  await cold.flush(module);
  cold.close();

  const [file] = storage.directories.get('wa-jit-cache-v1').values();
  const read = Promise.withResolvers();
  const started = Promise.withResolvers();
  const open = file.createSyncAccessHandle;
  file.createSyncAccessHandle = async options => {
    started.resolve();
    await read.promise;
    return open(options);
  };
  t.after(() => read.resolve());

  const warm = createBootCache(packageName, apk, options);
  t.after(() => warm.close());
  const restored = Promise.withResolvers();
  const next = Object.assign(appModule(t), nativeRuntime());
  const write = next.FS.writeFile;
  next.FS.writeFile = function (path, data) {
    write.call(this, path, data);
    if (path === `${root}/data`) restored.resolve();
  };
  let hydrated = false;
  const ready = warm.hydrate(next, Promise.resolve()).then(() => { hydrated = true; });
  await Promise.all([started.promise, restored.promise]);
  await new Promise(setImmediate);
  assert.equal(hydrated, false);
  read.resolve();
  await ready;
  assert.equal(warm.stats.jitCacheLoaded, 1);
  assert.deepEqual(warm.jit.get(pc, hash), wasm);
});

test('OPFS snapshots only dirty files and saves preferences ahead of bulk playback writes', async t => {
  installStorage(t, undefined, opfs().navigator);
  const root = `/data/user/0/${packageName}`;
  const module = appModule(t);
  const cache = createBootCache(packageName, apk, { appData: true });
  await cache.hydrate(module);
  const { FS } = module;
  const reads = [], directories = [];
  const { readFile, readdir } = FS;
  FS.readFile = path => { reads.push(path); return readFile(path); };
  FS.readdir = path => { directories.push(path); return readdir(path); };
  const preferences = `${root}/shared_prefs`;
  const files = `${root}/files`;
  const keva = `${files}/keva/settings.blk`;
  FS.mkdirTree(preferences);
  FS.mkdirTree(`${files}/before`);
  FS.mkdirTree(`${files}/keva`);
  FS.writeFile(`${preferences}/settings.xml`, 'one');
  FS.writeFile(`${files}/before/data`, 'initial');
  FS.writeFile(keva, 'original preference');
  await cache.flushAppData(module);

  reads.length = directories.length = 0;
  await cache.flushAppData(module);
  assert.deepEqual(reads, []);
  assert.deepEqual(directories, []);
  assert.equal(cache.stats.appDataFlushes, 1);

  FS.writeFile(`${files}/before/data`, 'changed');
  FS.writeFile(`${preferences}/settings.xml`, 'two');
  await cache.flushAppData(module, { preferencesOnly: true });
  assert.deepEqual(reads, [`${preferences}/settings.xml`]);
  assert.deepEqual(directories, []);

  assert.equal(module.waAppDataIsPreference(keva), true);
  assert.equal(module.waAppDataIsPreference(`${files}/before/data`), false);
  reads.length = 0;
  const beforeWriteback = cache.stats.appDataFlushes;
  module._wa_system_app_sync_preferences = () => {
    // Native pwrite reaches the already-open file through this hook.
    FS.write({ node: FS.lookupPath(keva).node }, 'mapped preference');
  };
  await cache.flushAppData(module, { preferencesOnly: true });
  assert.deepEqual(reads, [keva]);
  assert.deepEqual(directories, []);
  assert.equal(cache.stats.appDataFlushes, beforeWriteback + 1);
  delete module._wa_system_app_sync_preferences;
  reads.length = 0;
  await cache.flushAppData(module, { preferencesOnly: true });
  assert.deepEqual(reads, []);
  assert.equal(cache.stats.appDataFlushes, beforeWriteback + 1);

  reads.length = 0;
  FS.rename(`${files}/before`, `${files}/after`);
  await cache.flushAppData(module);
  assert.deepEqual(reads, [`${files}/after/data`]);
  cache.close();
  const restored = appModule(t);
  const warm = createBootCache(packageName, apk, { appData: true });
  await warm.hydrate(restored);
  assert.equal(new TextDecoder().decode(restored.FS.readFile(`${files}/after/data`)), 'changed');
  assert.equal(new TextDecoder().decode(restored.FS.readFile(`${preferences}/settings.xml`)), 'two');
  assert.equal(new TextDecoder().decode(restored.FS.readFile(keva)), 'mapped preference');
  assert.equal(restored.FS.analyzePath(`${files}/before`).object, undefined);
  warm.close();
});

test('AppData defers bulk snapshots through playback and flushes when idle or closing', async t => {
  const storage = opfs();
  installStorage(t, undefined, storage.navigator);
  t.mock.timers.enable({ apis: ['setTimeout', 'setInterval'] });
  let now = 0;
  t.mock.method(performance, 'now', () => now);
  const cache = createBootCache(packageName, apk, { appData: true });
  t.after(() => cache.close());
  const module = appModule(t);
  await cache.hydrate(module);
  const { FS } = module;
  const root = `/data/user/0/${packageName}`;
  FS.mkdirTree(`${root}/shared_prefs`);
  FS.writeFile(`${root}/shared_prefs/settings`, 'settings');
  FS.writeFile(`${root}/data`, 'ordinary file');
  const bulkSyncs = [];
  const preferenceSyncs = [];
  module._wa_system_app_sync_data = () => bulkSyncs.push(now);
  module._wa_system_app_sync_preferences = () => preferenceSyncs.push(now);
  let playing = true;
  cache.scheduleFlush(module, () => playing);

  const advance = async seconds => {
    for (let i = 0; i < seconds; ++i) {
      now += 1_000;
      t.mock.timers.tick(1_000);
      await new Promise(resolve => setImmediate(resolve));
    }
  };
  const saved = async () => readAppDataArchive(
    await storage.directories.get('wa-app-data-v1').get(`${packageName}.bin`).getFile(), true);

  await advance(4);
  assert.equal(cache.stats.appDataFlushes, 1);
  FS.writeFile(`${root}/shared_prefs/settings`, 'updated preference');
  await advance(11);
  assert.equal(cache.stats.appDataFlushes, 1);
  await advance(6);
  assert.equal(cache.stats.appDataFlushes, 2);
  assert.deepEqual(preferenceSyncs, [4_000, 16_000]);
  assert.deepEqual(bulkSyncs, []);
  assert((await saved()).has('shared_prefs/settings'));
  assert(!(await saved()).has('data'));

  playing = false;
  await advance(4);
  assert.deepEqual(bulkSyncs, []);
  await advance(4);
  assert.deepEqual(bulkSyncs, [28_000]);
  assert((await saved()).has('data'));

  playing = true;
  FS.writeFile(`${root}/late`, 'written during playback');
  cache.stopScheduling();
  await cache.flush(module, { required: true });
  assert((await saved()).has('late'));
  await advance(21);
  assert.deepEqual(bulkSyncs, [28_000, 29_000]);
});
