import assert from 'node:assert/strict';
import { test } from 'node:test';
import { crc32, deflateRawSync } from 'node:zlib';
import { ElfCache, writeElfCache } from '../../web/launcher/elf_cache.mjs';

const apkKey = 'a'.repeat(64);
const blockBytes = 64 * 1024;

function mockStorage() {
  const files = new Map();
  let directoryCreated = false;
  let clock = 0;
  const missing = () => new DOMException('Missing file', 'NotFoundError');
  const locked = () => new DOMException('File in use', 'NoModificationAllowedError');
  function newFile() {
    const file = { kind: 'file', data: new Uint8Array(), readers: 0, writing: false, modified: ++clock };
    file.getFile = async () => Object.assign(new Blob([file.data]), { lastModified: file.modified });
    file.createWritable = async () => {
      let pending;
      return {
        async write(text) { pending = new TextEncoder().encode(text); },
        async close() { file.data = pending; file.modified = ++clock; },
        async abort() {},
      };
    };
    file.createSyncAccessHandle = async ({ mode }) => {
      const readonly = mode === 'read-only';
      if (file.writing || (!readonly && file.readers)) throw locked();
      if (readonly) ++file.readers;
      else file.writing = true;
      let closed = false;
      return {
        getSize() { assert(!closed); return file.data.length; },
        read(target, { at }) {
          assert(!closed);
          const bytes = file.data.subarray(at, at + target.length);
          target.set(bytes);
          return bytes.length;
        },
        write(bytes, { at }) {
          assert(!closed && !readonly);
          if (at + bytes.length > file.data.length) {
            const grown = new Uint8Array(at + bytes.length);
            grown.set(file.data);
            file.data = grown;
          }
          file.data.set(bytes, at);
          file.modified = ++clock;
          return bytes.length;
        },
        truncate(size) { assert(!closed && !readonly); file.data = file.data.slice(0, size); },
        flush() { assert(!closed && !readonly); },
        close() {
          assert(!closed);
          closed = true;
          if (readonly) --file.readers;
          else file.writing = false;
        },
      };
    };
    return file;
  }
  const directory = {
    async *entries() { yield* files; },
    async getFileHandle(name, { create = false } = {}) {
      if (create && !files.has(name)) files.set(name, newFile());
      if (!files.has(name)) throw missing();
      return files.get(name);
    },
    async removeEntry(name) {
      const file = files.get(name);
      if (file?.readers || file?.writing) throw locked();
      files.delete(name);
    },
  };
  const storage = {
    async getDirectory() {
      return {
        async getDirectoryHandle(name, { create }) {
          assert.equal(name, 'wa-elf-cache-v1');
          if (create) directoryCreated = true;
          if (!directoryCreated) throw missing();
          return directory;
        },
      };
    },
  };
  return { files, storage };
}

function member(name = 'seek', size = 2 * blockBytes + 47, elf = true) {
  const data = Uint8Array.from({ length: size }, (_, i) => (i * 19 + (i >>> 10)) & 255);
  if (elf) data.set([0x7f, 0x45, 0x4c, 0x46, 2, 1, 1]);
  const compressed = deflateRawSync(data);
  const blob = new Blob(['APK prefix', compressed, 'APK suffix']);
  const apk = { async getFile() { return blob; } };
  const entry = [`lib/arm64-v8a/lib${name}.so`, crc32(data), size, 10, compressed.length];
  return { data, apk, entry };
}

function fixture(limitBytes) {
  const { files, storage } = mockStorage();
  const write = work => writeElfCache(work, { storage, limitBytes, locks: navigator.locks });
  async function open(apk, key = apkKey) {
    const cache = new ElfCache(key, apk, { storage, write });
    await cache.ready;
    return cache;
  }
  const records = () => [...files].filter(([name]) => name.endsWith('.elf'));
  return { open, records };
}

async function populate(store, { apk, entry }, key) {
  const cache = await store.open(apk, key);
  assert.equal(cache.open(...entry), 0);
  assert.deepEqual(cache.stats, { elfCacheHits: 0, elfCacheMisses: 1, elfCacheBytes: 0 });
  await cache.flush();
  cache.close();
}

test('inflated ELF round-trips through OPFS and serves unaligned shared heap reads', async () => {
  const store = fixture();
  const file = member();
  await populate(store, file);
  const cache = await store.open(file.apk);
  const id = cache.open(...file.entry);
  assert(id > 0);
  const out = new Uint8Array(new SharedArrayBuffer(100));
  assert(cache.read(id, out, blockBytes - 45));
  assert.deepEqual(out, file.data.slice(blockBytes - 45, blockBytes + 55));
  assert(cache.read(id, out, blockBytes + 13));
  assert.deepEqual(out, file.data.slice(blockBytes + 13, blockBytes + 113));
  assert(!cache.read(id, out, file.data.length - 1));
  assert.deepEqual(cache.stats, { elfCacheHits: 1, elfCacheMisses: 0, elfCacheBytes: 200 });
  await cache.flush();
  cache.close();
  assert.equal(store.records()[0][1].readers, 0);
});

test('APK key, entry name, CRC and size all identify a record', async () => {
  const store = fixture();
  const file = member();
  await populate(store, file);
  const other = await store.open(file.apk, 'b'.repeat(64));
  const cache = await store.open(file.apk);
  const [name, crc, size, offset, compressedSize] = file.entry;
  assert.equal(other.open(...file.entry), 0);
  assert.equal(cache.open(name, (crc ^ 1) >>> 0, size, offset, compressedSize), 0);
  assert.equal(cache.open(name, crc, size - 1, offset, compressedSize), 0);
  assert.equal(cache.open(name, crc, size + 1, offset, compressedSize), 0);
  await cache.flush();
  await populate(store, member('invalid', 512, false));
  assert.equal(store.records().length, 1);
  assert(cache.open(...file.entry) > 0);
  assert.equal(cache.open('lib/arm64-v8a/libother.so', crc, size, offset, compressedSize), 0);
  cache.close();
  other.close();
});

test('truncated, malformed and same-size corrupt records fall back and can be repaired', async () => {
  const store = fixture();
  const file = member();
  await populate(store, file);
  for (const damage of ['size', 'header', 'payload', 'checksums']) {
    const [, record] = store.records()[0];
    if (damage === 'size') record.data = record.data.slice(0, -1);
    if (damage === 'header') record.data[0] ^= 1;
    if (damage === 'payload') record.data[record.data.length >> 1] ^= 1;
    if (damage === 'checksums') record.data[record.data.length - 1] ^= 1;
    let cache = await store.open(file.apk);
    let id = cache.open(...file.entry);
    const out = new Uint8Array(50);
    const offset = blockBytes + 5;
    if (damage === 'payload') {
      assert(id > 0);
      assert.equal(cache.read(id, out, offset), false);
      assert.equal(cache.read(id, out, 0), false);
    } else {
      assert.equal(id, 0);
    }
    assert.equal(cache.stats.elfCacheMisses, 1);
    await cache.flush();
    cache.close();
    cache = await store.open(file.apk);
    id = cache.open(...file.entry);
    assert(id > 0 && cache.read(id, out, offset));
    assert.deepEqual(out, file.data.slice(offset, offset + out.length));
    cache.close();
  }
});

test('quota eviction keeps the most recently read entry across APK keys', async () => {
  const size = 1024;
  const store = fixture(2 * (size + 24));
  const a = member('a', size), b = member('b', size), c = member('c', size);
  const otherKey = 'b'.repeat(64);
  await populate(store, a);
  await populate(store, b, otherKey);
  const cache = await store.open(a.apk);
  assert(cache.read(cache.open(...a.entry), new Uint8Array(size), 0));
  await cache.flush();
  cache.close();
  await populate(store, c, 'c'.repeat(64));
  const names = store.records().map(([name]) => name);
  assert.equal(names.length, 2);
  assert.deepEqual(names.map(name => name.split('%2F').at(-1)).sort(), ['liba.so.elf', 'libc.so.elf']);
});

test('eviction skips records held by another foreground worker', async () => {
  const size = 1024;
  const store = fixture(size + 24);
  const a = member('a', size), b = member('b', size);
  const otherKey = 'b'.repeat(64);
  await populate(store, a);
  const reader = await store.open(a.apk);
  await populate(store, b, otherKey);
  assert(reader.read(reader.open(...a.entry), new Uint8Array(size), 0));
  assert(store.records()[0][0].endsWith('liba.so.elf'));
  reader.close();
  await populate(store, b, otherKey);
  assert(store.records()[0][0].endsWith('libb.so.elf'));
});
