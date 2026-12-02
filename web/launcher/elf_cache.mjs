const directoryName = 'wa-elf-cache-v1';
const writerName = 'wa-elf-cache-writer';
const usageName = 'used.json';
const blockBytes = 64 * 1024;
const limitEntryBytes = 256 * 1024 * 1024;
const magic = 0x464c4557; // WELF
const headerBytes = 20;
const encoder = new TextEncoder();
const apkKeyPattern = /^[0-9a-f]{64}$/;
const filePattern = /^[0-9a-f]{64}-([1-9][0-9]{0,8})-([0-9a-f]{8})-.+\.so\.elf$/;
const maxFiles = 512;
const crcByte = Uint32Array.from({ length: 256 }, (_, crc) => {
  for (let bit = 0; bit < 8; ++bit) crc = (crc >>> 1) ^ (crc & 1 ? 0xedb88320 : 0);
  return crc;
});
const nextCrcByte = table => table.map(crc => (crc >>> 8) ^ crcByte[crc & 255]);
const crcSecond = nextCrcByte(crcByte);
const crcThird = nextCrcByte(crcSecond);
const crcFourth = nextCrcByte(crcThird);

function crc32(bytes, previous = 0) {
  let crc = previous ^ -1;
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  let i = 0;
  for (; i + 4 <= bytes.length; i += 4) {
    const word = crc ^ view.getUint32(i, true);
    crc = crcFourth[word & 255] ^ crcThird[(word >>> 8) & 255] ^ crcSecond[(word >>> 16) & 255] ^ crcByte[word >>> 24];
  }
  for (; i < bytes.length; ++i) crc = (crc >>> 8) ^ crcByte[(crc ^ bytes[i]) & 255];
  return (crc ^ -1) >>> 0;
}

function entryFile(apkKey, { name, size, crc }) {
  if (!apkKeyPattern.test(apkKey) || !name.endsWith('.so') ||
      !Number.isInteger(size) || size < 52 || size > limitEntryBytes ||
      !Number.isInteger(crc) || crc < 0 || crc > 0xffffffff) return;
  const file = `${apkKey}-${size}-${crc.toString(16).padStart(8, '0')}-${encodeURIComponent(name)}.elf`;
  if (file.length <= 255) return file;
}

function checksumBytes(size) { return Math.ceil(size / blockBytes) * 4; }
function recordBytes(size) { return headerBytes + size + checksumBytes(size); }

// A commit header binds the payload and its block checksums to the ZIP identity.
function checkHeader(header, file, fileSize, size, crc) {
  const view = new DataView(header.buffer);
  return fileSize === recordBytes(size) && view.getUint32(0, true) === magic &&
    view.getUint32(4, true) === size && view.getUint32(8, true) === crc &&
    view.getUint32(12, true) === crc32(encoder.encode(file));
}

async function cacheDirectory(storage, create) {
  const root = await storage.getDirectory();
  return root.getDirectoryHandle(directoryName, { create });
}

export class ElfCache {
  stats = { elfCacheHits: 0, elfCacheMisses: 0, elfCacheBytes: 0 };
  #records = new Map();
  #invalid = new Set();
  #readers = [null];
  #pending = new Map();
  #used = new Set();
  #scratch;
  #closed = false;
  #flushing;
  #finishWriter;
  #apkKey;
  #apk;
  #write;

  constructor(apkKey, apk, { storage, write } = {}) {
    this.#apkKey = apkKey;
    this.#apk = apk;
    this.#write = write;
    this.ready = this.#preload(storage).catch(() => {});
  }

  async #preload(storage) {
    if (!apkKeyPattern.test(this.#apkKey)) return;
    const directory = await cacheDirectory(storage ?? globalThis.navigator?.storage, false);
    const prefix = `${this.#apkKey}-`;
    let batch = [], files = 0;
    for await (const [file, handle] of directory.entries()) {
      if (this.#closed || files >= maxFiles) break;
      if (handle.kind !== 'file' || !file.startsWith(prefix)) continue;
      const match = filePattern.exec(file);
      if (!match || Number(match[1]) > limitEntryBytes) continue;
      batch.push(this.#load(file, handle, Number(match[1]), parseInt(match[2], 16)));
      ++files;
      if (batch.length === 24) {
        await Promise.all(batch);
        batch = [];
      }
    }
    await Promise.all(batch);
  }

  async #load(file, handle, size, crc) {
    let access;
    try {
      access = await handle.createSyncAccessHandle({ mode: 'read-only' });
      if (this.#closed) return;
      const header = new Uint8Array(headerBytes);
      const checksums = new Uint8Array(checksumBytes(size));
      if (access.read(header, { at: 0 }) !== header.length ||
          !checkHeader(header, file, access.getSize(), size, crc) ||
          access.read(checksums, { at: headerBytes + size }) !== checksums.length ||
          crc32(checksums) !== new DataView(header.buffer).getUint32(16, true)) {
        this.#invalid.add(file);
        return;
      }
      this.#records.set(file, { access, checksums: new DataView(checksums.buffer),
        verified: new Uint8Array(checksums.length / 4) });
      access = undefined;
    } catch { /* A missing or locked file can be served from the APK. */ }
    finally { access?.close(); }
  }

  open(name, crc, size, offset, compressedSize) {
    if (this.#closed) return 0;
    const entry = { name, crc, size, offset, compressedSize };
    const file = entryFile(this.#apkKey, entry);
    if (!file) return 0;
    const record = this.#records.get(file);
    if (!record) {
      this.#pending.set(file, { ...entry, repair: this.#invalid.delete(file) });
      ++this.stats.elfCacheMisses;
      return 0;
    }
    if (!record.id) {
      record.entry = entry;
      record.file = file;
      record.id = this.#readers.push(record) - 1;
    }
    return record.id;
  }

  read(id, target, offset) {
    const record = this.#readers[id];
    if (!record || !Number.isSafeInteger(offset) || offset < 0 ||
        target.byteLength > record.entry.size - offset) return false;
    const { access, checksums, entry, file, verified } = record;
    try {
      for (let done = 0; done < target.byteLength;) {
        const position = offset + done;
        const block = Math.floor(position / blockBytes);
        const start = block * blockBytes;
        const size = Math.min(blockBytes, entry.size - start);
        const skip = position - start;
        const length = Math.min(size - skip, target.byteLength - done);
        const out = target.subarray(done, done + length);
        if (verified[block]) {
          if (access.read(out, { at: headerBytes + position }) !== length) throw new Error('Short ELF read');
        } else {
          const bytes = length === size ? out : (this.#scratch ??= new Uint8Array(blockBytes)).subarray(0, size);
          if (access.read(bytes, { at: headerBytes + start }) !== size ||
              crc32(bytes) !== checksums.getUint32(block * 4, true)) throw new Error('Corrupt ELF cache block');
          if (bytes !== out) out.set(bytes.subarray(skip, skip + length));
          verified[block] = 1;
        }
        done += length;
      }
      if (!record.hit) {
        record.hit = true;
        this.#used.add(file);
        ++this.stats.elfCacheHits;
      }
      this.stats.elfCacheBytes += target.byteLength;
      return true;
    } catch {
      this.#readers[id] = null;
      this.#records.delete(file);
      this.#pending.set(file, { ...entry, repair: true });
      ++this.stats.elfCacheMisses;
      access.close();
      return false;
    }
  }

  flush() {
    if (this.#flushing || this.#closed || !(this.#pending.size || this.#used.size)) return this.#flushing;
    this.#flushing = this.#flush().finally(() => { this.#flushing = undefined; });
    return this.#flushing;
  }

  async #flush() {
    while (!this.#closed && (this.#pending.size || this.#used.size)) {
      const work = { apkKey: this.#apkKey, apk: this.#apk,
        entries: [...this.#pending.values()], used: [...this.#used] };
      this.#pending.clear();
      this.#used.clear();
      try {
        await (this.#write ? this.#write(work) : this.#writeInWorker(work));
      } catch { /* Cache writes are opportunistic. */ }
    }
  }

  #writeInWorker(work) {
    return new Promise(resolve => {
      const worker = new Worker(import.meta.url, { type: 'module', name: writerName });
      const finish = this.#finishWriter = () => {
        this.#finishWriter = undefined;
        worker.terminate();
        resolve();
      };
      worker.onmessage = finish;
      worker.onerror = event => { event.preventDefault(); finish(); };
      try { worker.postMessage(work); }
      catch { finish(); }
    });
  }

  close() {
    this.#closed = true;
    this.#finishWriter?.();
    for (const { access } of this.#records.values()) access.close();
    this.#records.clear();
    this.#readers.length = 1;
    this.#pending.clear();
    this.#used.clear();
  }
}

async function writeRecord(handle, file, apk, { offset, compressedSize, size, crc }) {
  const access = await handle.createSyncAccessHandle({ mode: 'readwrite' });
  try {
    access.truncate(0);
    const write = (bytes, at) => {
      if (access.write(bytes, { at }) !== bytes.length) throw new Error('Short ELF write');
    };
    const checksums = new Uint8Array(checksumBytes(size));
    const table = new DataView(checksums.buffer);
    const block = new Uint8Array(blockBytes);
    let position = 0, buffered = 0, checksum = 0;
    const writeBlock = () => {
      const bytes = block.subarray(0, buffered);
      if (!position && (bytes[0] !== 0x7f || bytes[1] !== 0x45 || bytes[2] !== 0x4c || bytes[3] !== 0x46))
        throw new Error('Invalid ELF signature');
      checksum = crc32(bytes, checksum);
      table.setUint32(position / blockBytes * 4, crc32(bytes), true);
      write(bytes, headerBytes + position);
      position += buffered;
      buffered = 0;
    };
    // Stream only the selected ZIP member on this background worker. It
    // needs no snapshot of the app heap or of the entire inflated member.
    const stream = apk.slice(offset, offset + compressedSize).stream()
      .pipeThrough(new DecompressionStream('deflate-raw'));
    for await (const bytes of stream) {
      if (bytes.length > size - position - buffered) throw new Error('Oversized ELF stream');
      for (let start = 0; start < bytes.length;) {
        const count = Math.min(bytes.length - start, blockBytes - buffered);
        block.set(bytes.subarray(start, start + count), buffered);
        buffered += count;
        start += count;
        if (buffered === blockBytes) writeBlock();
      }
    }
    if (buffered) writeBlock();
    if (position !== size || checksum !== crc) throw new Error('ELF ZIP size or CRC mismatch');
    write(checksums, headerBytes + size);
    access.flush();
    const header = new Uint8Array(headerBytes);
    const view = new DataView(header.buffer);
    view.setUint32(0, magic, true);
    view.setUint32(4, size, true);
    view.setUint32(8, crc, true);
    view.setUint32(12, crc32(encoder.encode(file)), true);
    view.setUint32(16, crc32(checksums), true);
    write(header, 0);
    access.flush();
    return true;
  } catch {
    access.truncate(0);
    return false;
  } finally {
    access.close();
  }
}

async function readUsage(directory) {
  try {
    const file = await (await directory.getFileHandle(usageName)).getFile();
    if (file.size <= 1024 * 1024) return JSON.parse(await file.text()) ?? {};
  } catch { /* Unrecorded entries are ordered by modification time. */ }
  return {};
}

export async function writeElfCache({ apkKey, apk, entries, used }, {
  storage = globalThis.navigator?.storage, locks = globalThis.navigator?.locks,
  limitBytes = 768 * 1024 * 1024,
} = {}) {
  if (!apkKeyPattern.test(apkKey) || !storage || !locks) return;
  await locks.request(`${directoryName}/write`, async () => {
    const directory = await cacheDirectory(storage, true);
    const usage = await readUsage(directory);
    const files = new Map();
    let bytes = 0, clock = Date.now();
    for await (const [file, handle] of directory.entries()) {
      if (handle.kind !== 'file' || !filePattern.test(file)) continue;
      const stored = await handle.getFile();
      const time = Number.isSafeInteger(usage[file]) ? usage[file] : stored.lastModified;
      files.set(file, { handle, bytes: stored.size, time });
      bytes += stored.size;
      clock = Math.max(clock, time);
    }
    const estimate = await storage.estimate?.().catch(() => undefined);
    const available = estimate?.quota - estimate?.usage;
    if (Number.isFinite(available)) limitBytes = Math.min(limitBytes, bytes + Math.max(0, available));
    const pinned = new Set(used);
    for (const file of used) {
      const record = files.get(file);
      if (record) record.time = ++clock;
    }
    const source = entries.length ? await apk.getFile() : undefined;
    for (const entry of entries) {
      const file = entryFile(apkKey, entry);
      if (!file || !Number.isSafeInteger(entry.offset) || entry.offset < 0 ||
          !Number.isSafeInteger(entry.compressedSize) || entry.compressedSize <= 0 ||
          entry.compressedSize > source.size - entry.offset) continue;
      const required = recordBytes(entry.size);
      if (required > limitBytes) continue;
      const old = files.get(file);
      if (old && !entry.repair) {
        try {
          const stored = await old.handle.getFile();
          const header = new Uint8Array(await stored.slice(0, headerBytes).arrayBuffer());
          if (header.length === headerBytes && checkHeader(header, file, stored.size, entry.size, entry.crc)) {
            old.time = ++clock;
            continue;
          }
        } catch { /* The file can be repaired below when no reader holds it. */ }
      }
      const fits = () => bytes + required - (old?.bytes ?? 0) <= limitBytes &&
        files.size + Number(!old) <= maxFiles;
      if (!fits()) {
        for (const [victim, record] of [...files].sort((a, b) => a[1].time - b[1].time)) {
          if (victim === file || pinned.has(victim)) continue;
          try { await directory.removeEntry(victim); }
          catch { continue; }
          files.delete(victim);
          bytes -= record.bytes;
          if (fits()) break;
        }
      }
      if (!fits()) continue;
      try {
        const handle = old?.handle ?? await directory.getFileHandle(file, { create: true });
        const committed = await writeRecord(handle, file, source, entry);
        bytes -= old?.bytes ?? 0;
        if (committed) {
          files.set(file, { handle, bytes: required, time: ++clock });
          bytes += required;
        } else {
          files.set(file, { handle, bytes: 0, time: 0 });
          await directory.removeEntry(file);
          files.delete(file);
        }
      } catch { /* Full storage, concurrent readers and invalid streams are cache misses. */ }
    }
    const usageHandle = await directory.getFileHandle(usageName, { create: true });
    const writer = await usageHandle.createWritable();
    try {
      await writer.write(JSON.stringify(Object.fromEntries([...files].map(([file, record]) => [file, record.time]))));
      await writer.close();
    } catch {
      await writer.abort().catch(() => {});
    }
  });
}

if (globalThis.name === writerName) {
  globalThis.onmessage = async ({ data }) => {
    try { await writeElfCache(data); }
    catch { /* Storage is optional. */ }
    globalThis.postMessage(null);
  };
}
