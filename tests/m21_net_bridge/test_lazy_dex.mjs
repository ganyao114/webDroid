import assert from 'node:assert/strict';
import { closeSync, fstatSync, openSync, readSync } from 'node:fs';
import { readFile } from 'node:fs/promises';
import { basename, resolve } from 'node:path';
import { pathToFileURL } from 'node:url';
import { crc32 } from 'node:zlib';

import { apkReadChunkBytes, measureApkReads, withApkFile } from '../../web/launcher/abi_helpers.mjs';
import { createBootCache } from '../../web/launcher/boot_cache.mjs';

const [runtime, apk] = process.argv.slice(2);
let fd;
try { fd = openSync(apk, 'r'); }
catch (error) {
  if (error.code !== 'ENOENT') throw error;
  console.log('APK is absent');
  process.exit(0);
}

// Node models the OPFS handle operations. The class-directory bytes, fingerprint,
// CRC validation and cache lifecycle use the same paths as the foreground worker.
const directories = new Map();
const storage = { async getDirectory() {
  return { async getDirectoryHandle(name, { create = false } = {}) {
    if (create && !directories.has(name)) directories.set(name, new Map());
    const files = directories.get(name);
    if (!files) throw new Error('Missing directory');
    return {
      async *entries() { yield* files; },
      async removeEntry(file) { files.delete(file); },
      async getFileHandle(file, { create = false } = {}) {
        if (create && !files.has(file)) files.set(file, { kind: 'file', bytes: Buffer.alloc(0) });
        const entry = files.get(file);
        if (!entry) throw new Error('Missing file');
        return {
          async getFile() { return { size: entry.bytes.length, lastModified: 0 }; },
          async createSyncAccessHandle() {
            return {
              getSize: () => entry.bytes.length,
              read(target, { at }) {
                const bytes = entry.bytes.subarray(at, at + target.byteLength);
                target.set(bytes);
                return bytes.length;
              },
              close() {},
            };
          },
          async createWritable() {
            const chunks = [];
            return {
              async write(chunk) { chunks.push(chunk); },
              async close() { entry.bytes = Buffer.concat(chunks); },
              async abort() {},
            };
          },
        };
      },
    };
  } };
} };
Object.defineProperty(globalThis, 'navigator', { value: { storage, locks: { request: (_, run) => run() } } });

try {
  const { default: load } = await import(pathToFileURL(resolve(runtime)).href);
  const module = await load({ wasmBinary: await readFile(runtime.replace(/\.mjs$/, '.wasm')) });
  const scratch = Buffer.allocUnsafe(apkReadChunkBytes);
  const source = measureApkReads(fstatSync(fd).size, (target, position) => {
    const count = readSync(fd, scratch, 0, target.byteLength, position);
    target.set(scratch.subarray(0, count));
    return count;
  });
  const douyin = basename(apk) === 'douyin_arm64.apk';
  const boot = async hit => {
    const cache = createBootCache(basename(apk), source, { dex: true });
    await cache.ready;
    const before = source.stats.apkReadBytes;
    let indexReads;
    module.onIndexed = () => {
      indexReads = source.stats.apkReadBytes - before;
      assert.equal(cache.stats.loadedDexFiles, 0);
      assert.equal(cache.stats.loadedDexBytes, 0);
    };
    module.waApkDex = { directory: cache.dexClasses, dex: cache.dex, stats: cache.stats };
    try {
      withApkFile(module, source, path => {
        const bytes = Buffer.from(`${path}\0`);
        const address = module._malloc(bytes.length);
        try {
          module.HEAPU8.set(bytes, address);
          assert.equal(module._wa_m21_probe_dex(address, Number(douyin)), 0);
        } finally {
          module._free(address);
        }
      });
      assert(indexReads > 0);
      assert.equal(cache.stats.dexClassCacheHits, hit ? 1 : 0);
      assert.equal(cache.stats.dexClassCacheMisses, hit ? 0 : 1);
      assert.equal(cache.stats.dexCacheMisses, hit ? 2 : (douyin ? 54 : 18) + 2);
      assert.equal(cache.stats.loadedDexFiles, 2);
      console.log(JSON.stringify({ classDirectoryHit: hit, indexApkReadBytes: indexReads,
        loadedDexBytes: cache.stats.loadedDexBytes, wasmLinearBytes: module.HEAPU8.byteLength }));
      await cache.flush(module);
      return indexReads;
    } finally {
      cache.close();
      delete module.waApkDex;
    }
  };
  const cold = await boot(false);
  assert(await boot(true) < cold / 20, 'Warm lookup should read the ZIP directory only');
  const cacheFile = directories.get('wa-dex-classes-v1').values().next().value;
  const header = new DataView(cacheFile.bytes.buffer, cacheFile.bytes.byteOffset, cacheFile.bytes.byteLength);
  // Simulate a different central-directory CRC under the same sampled fingerprint.
  header.setUint32(32, header.getUint32(32, true) ^ 1, true);
  header.setUint32(20, crc32(cacheFile.bytes.subarray(24)), true);
  assert.equal(await boot(false), cold);
  assert(await boot(true) < cold / 20, 'Stale index should be replaced');
} finally {
  closeSync(fd);
}
