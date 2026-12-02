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

import { CACHE_SCHEMA_VERSION, JIT_FORMAT_VERSION, createBootCache, deriveApkKey } from '../../web/launcher/boot_cache.mjs';

const packageName = 'org.wasmandroid.cachetest';
const apk = new Uint8Array(32 * 1024);
const wasm = Uint8Array.of(0, 97, 115, 109, 1, 0, 0, 0);
const pc = 0xf123456789abcdefn;
const hash = 0xff98765432101234n;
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
  const state = { files: new Map(), evicted: [], aborted: 0, writeFailures: 0 };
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
        file.createSyncAccessHandle = async () => ({
          getSize: () => file.content.byteLength,
          read(target, { at }) {
            const source = file.content.subarray(at, at + target.byteLength);
            target.set(source);
            return source.byteLength;
          },
          write(source, { at }) {
            file.content.set(new Uint8Array(source.buffer, source.byteOffset, source.byteLength), at);
            file.modified = ++clock;
            return source.byteLength;
          },
          flush() {},
          close() {},
        });
        file.createWritable = async () => {
          const chunks = [];
          return {
            async write(data) {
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
          directories.set(name, directory(name === 'wa-dex-cache-v1' ? state.files : new Map()));
        }
        return directories.get(name);
      },
    }) },
    locks: {
      request(name, operation) {
        assert.match(name, /^wa-(dex-cache-v1|app-data-v1\/[^/]+\.bin)$/);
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
  const cold = createBootCache(packageName, apk);
  assert.equal(cold.jit.get(pc, hash), undefined);
  cold.jit.put(BigInt.asIntN(64, pc), BigInt.asIntN(64, hash), wasm);
  cold.jit.put(pc + 1n, hash, wasm);
  assert.equal(cold.stats.jitCacheMisses, 1);
  assert.equal(database.records.size, 0);
  await cold.jit.flush();
  assert.equal(database.records.size, 1);
  const record = new DataView(database.records.values().next().value);
  assert.equal(record.byteLength, 8 + 2 * (20 + wasm.byteLength));
  assert.equal(record.getUint32(4, true), JIT_FORMAT_VERSION);
  assert.equal(record.getBigUint64(8, true), pc);
  assert.equal(record.getBigUint64(16, true), hash);
  cold.close();

  const reads = database.reads;
  const warm = createBootCache(packageName, apk);
  await warm.ready;
  assert.equal(database.reads - reads, 1);
  assert.equal(warm.stats.jitCacheLoaded, 2);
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
  const lookup = new Function('WebAssembly', 'Module', 'owner', 'pc', 'code_hash', 'slot', body);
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
    assert.deepEqual(Object.keys(snapshot).sort(), ['bytesBuffer', 'generation', 'lookups', 'mask', 'pc', 'tableBuffer']);
    assert.equal(snapshot.pc, -1n);
    assert.equal(snapshot.generation, 0n);
    return snapshot;
  };
  // Four hashes for the same PC all start in slot 7 of the eight-slot table.
  const firstHash = (hash & ~7n) | ((7n ^ (hash >> 32n) ^ (pc >> 2n) ^ (pc >> 34n)) & 7n);
  const hashes = Array.from({ length: 4 }, (_, i) => firstHash + 8n * BigInt(i));
  const units = hashes.map((_, i) => nativeJitUnit(i + 1));

  const cold = createBootCache(packageName, pendingApk, options);
  await cold.ready;
  const { port1, port2 } = connect(cold)();
  const empty = await snapshotFrom(port2);
  assert.equal(empty.tableBuffer, undefined);
  assert.equal(empty.bytesBuffer, undefined);
  const rejected = once(port1, 'message');
  port2.postMessage([
    { generation: 5n, pc: pc + 1n, module: new WebAssembly.Module(wasm) },
    { generation: 4n, pc: pc + 1n, codeHash: hash, bytes: wasm },
  ]);
  await rejected;
  for (const [i, codeHash] of hashes.entries()) {
    const accepted = once(port1, 'message');
    port2.postMessage([{ generation: 5n + BigInt(i), pc, codeHash, bytes: units[i] }]);
    await accepted;
  }
  await cold.jit.flush();
  cold.close();

  const { promise: delayedKey, resolve: releaseKey } = Promise.withResolvers();
  const warm = createBootCache(packageName, pendingApk, { ...options, apkKey: delayedKey });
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
    assert.equal(lookup(worker, 1, pc, hashes[0], 1), 1);
    assert.equal(table.get(1)(0), 1n);
    assert.equal(lookup(worker, 1, BigInt.asIntN(64, pc), BigInt.asIntN(64, hashes[1]), 2), 1);
    assert.equal(table.get(2)(0), 23n);
    assert.equal(lookup(worker, 1, pc, hashes[3], 3), 1);
    assert.equal(table.get(3)(0), 4n);
    assert.equal(lookup(worker, 1, pc, firstHash + 32n, 4), 0);
    assert.equal(lookup(worker, 1, pc ^ (1n << 62n), hashes[1], 4), 0);
  }
  keys[3 * 3] = 0n;
  bytes[bytes.length - 2] = 2;
  assert.equal(warm.stats.jitWorkerCacheHits, 12);
  assert.equal(warm.stats.jitWorkerCacheMisses, 8);
  warm.close();
});

test('JIT loads reject stale keys, corrupt headers and truncated records', async t => {
  const database = indexedDb();
  installStorage(t, database, undefined);
  const cold = createBootCache(packageName, apk);
  cold.jit.put(pc, hash, wasm);
  await cold.jit.flush();
  cold.close();
  const changed = apk.slice();
  changed[0] = 1;
  const stale = createBootCache(packageName, changed);
  await stale.ready;
  assert.equal(stale.jit.get(pc, hash), undefined);
  stale.close();

  const [key, valid] = database.records.entries().next().value;
  const badMagic = valid.slice(0), badVersion = valid.slice(0), staleVersion = valid.slice(0), badWasm = valid.slice(0);
  new DataView(badMagic).setUint32(0, 0, true);
  new DataView(badVersion).setUint32(4, JIT_FORMAT_VERSION + 1, true);
  new DataView(staleVersion).setUint32(4, 1, true);
  new Uint8Array(badWasm)[28] = 1;
  const duplicate = new Uint8Array(valid.byteLength * 2 - 8);
  duplicate.set(new Uint8Array(valid));
  duplicate.set(new Uint8Array(valid, 8), valid.byteLength);
  for (const bad of [badMagic, badVersion, staleVersion, badWasm, valid.slice(0, -1), duplicate.buffer]) {
    database.records.set(key, bad);
    const cache = createBootCache(packageName, apk);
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
  const first = createBootCache(packageName, apk);
  const second = createBootCache(packageName, apk);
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

  const warm = createBootCache(packageName, apk);
  await warm.ready;
  assert.equal(warm.stats.jitCacheLoaded, 3);
  assert.equal(warm.jit.get(pc + 2n, hash).byteLength, large.byteLength);
  database.denyWrites = true;
  warm.jit.put(pc + 3n, hash, wasm);
  await warm.jit.flush();
  assert.deepEqual(warm.jit.get(pc + 3n, hash), wasm);
  warm.close();
  const reloaded = createBootCache(packageName, apk);
  await reloaded.ready;
  assert.equal(reloaded.stats.jitCacheLoaded, 3);
  assert.equal(reloaded.jit.get(pc + 3n, hash), undefined);
  reloaded.close();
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
  FS.writeFile(`${path}/files/large.bin`, new Uint8Array(4 * 1024 * 1024 + 1));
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

test('MEMFS hydration restores bytes and metadata using one lookup per directory', async t => {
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
  const manifest = new TextEncoder().encode(JSON.stringify(entries.map(([name, data, mode, time]) =>
    [name, data?.byteLength ?? -1, mode, time])));
  const header = new Uint8Array(4);
  new DataView(header.buffer).setUint32(0, manifest.byteLength, true);
  const directory = await (await storage.navigator.storage.getDirectory())
    .getDirectoryHandle('wa-app-data-v1', { create: true });
  const output = await (await directory.getFileHandle(`${packageName}.bin`, { create: true })).createWritable();
  await output.write(new Blob([header, manifest, ...files.map(([, data]) => data)]));
  await output.close();

  const mount = { type: {} };
  const operations = { mknod(dir, name, mode) {
    assert(!Object.hasOwn(dir.contents, name));
    assert.equal(FS.nodePermissions(dir, 'wx'), 0);
    dir.mtime = 0;
    const node = { mount, node_ops: operations, mode, mtime: 0,
      contents: FS.isDir(mode) ? {} : new Uint8Array(), usedBytes: 0 };
    return dir.contents[name] = node;
  } };
  const find = path => path.split('/').filter(Boolean).reduce((dir, name) => dir.contents[name], FS.root);
  const FS = {
    root: { mount, mode: 0o40777, contents: {} },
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
  assert.notEqual(find(`${root}/files/keva/file-0`).contents.buffer, find(`${root}/files/keva/file-1`).contents.buffer);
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
