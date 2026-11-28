const archiveDirectory = 'wa-app-data-v1';
const maxFileBytes = 4 * 1024 * 1024;
const cacheDirectories = new Set(['cache', 'code_cache', 'code cache', 'gpucache']);
const encoder = new TextEncoder();
const decoder = new TextDecoder('utf-8', { fatal: true });

function parent(path) {
  const slash = path.lastIndexOf('/');
  return slash < 0 ? '' : path.slice(0, slash);
}

export async function readAppDataArchive(file, loadBytes = false) {
  if (file.size < 4) throw new Error('Missing app data header');
  const header = new DataView(await file.slice(0, 4).arrayBuffer());
  const dataStart = 4 + header.getUint32(0, true);
  if (dataStart > file.size) throw new Error('Truncated app data header');
  const manifest = JSON.parse(decoder.decode(await file.slice(4, dataStart).arrayBuffer()));
  const bytes = loadBytes ? new Uint8Array(await file.arrayBuffer()) : undefined;
  const entries = new Map();
  let offset = dataStart;
  for (const [name, size, mode, modified] of manifest) {
    if (typeof name !== 'string' || name.includes('\0') || name.split('/').some(part => !part || part === '.' || part === '..') ||
        entries.has(name) || !Number.isInteger(size) || size < -1 || size > maxFileBytes || size > file.size - offset ||
        !Number.isInteger(mode) || mode < 0 || mode > 0o777 || !Number.isSafeInteger(modified)) {
      throw new Error('Invalid app data entry');
    }
    const data = size < 0 ? null : bytes ? bytes.subarray(offset, offset + size) : file.slice(offset, offset + size);
    entries.set(name, { mode, modified, data });
    offset += Math.max(0, size);
  }
  if (offset !== file.size || [...entries.keys()].some(name => parent(name) && entries.get(parent(name))?.data !== null)) {
    throw new Error('Invalid app data directory');
  }
  return entries;
}

function makeArchive(entries) {
  const manifest = [];
  const payload = [];
  for (const [name, { mode, modified, data }] of entries) {
    manifest.push([name, data === null ? -1 : data.size ?? data.byteLength, mode, modified]);
    if (data !== null) payload.push(data);
  }
  const metadata = encoder.encode(JSON.stringify(manifest));
  const header = new Uint8Array(4);
  new DataView(header.buffer).setUint32(0, metadata.byteLength, true);
  return new Blob([header, metadata, ...payload]);
}

function snapshot(FS, root) {
  const entries = new Map();
  const node = FS.analyzePath(root, true).object;
  if (!node || !FS.isDir(node.mode)) return entries;
  const pending = [''];
  while (pending.length) {
    const directory = pending.pop();
    for (const name of FS.readdir(directory ? `${root}/${directory}` : root)) {
      if (name === '.' || name === '..') continue;
      const relative = directory ? `${directory}/${name}` : name;
      const path = `${root}/${relative}`;
      const { mode, size, mtime } = FS.lstat(path);
      if (FS.isDir(mode) && !cacheDirectories.has(name.toLowerCase())) {
        pending.push(relative);
        entries.set(relative, { mode: mode & 0o777, modified: mtime.getTime(), data: null });
      } else if (FS.isFile(mode) && size <= maxFileBytes) {
        entries.set(relative, { mode: mode & 0o777, modified: mtime.getTime(), data: FS.readFile(path) });
      }
    }
  }
  return entries;
}

function unchanged(a, b) {
  if (!b || a.mode !== b.mode) return false;
  if (a.data === null) return b.data === null;
  if (a.modified !== b.modified || a.data.byteLength !== b.data?.byteLength) return false;
  const length = a.data.byteLength;
  const words = length - length % 4;
  if (words) {
    const current = new DataView(a.data.buffer, a.data.byteOffset, words);
    const saved = new DataView(b.data.buffer, b.data.byteOffset, words);
    for (let i = 0; i < words; i += 4) {
      if (current.getUint32(i, true) !== saved.getUint32(i, true)) return false;
    }
  }
  for (let i = words; i < length; ++i) if (a.data[i] !== b.data[i]) return false;
  return true;
}

function removeTree(entries, path) {
  if (entries.get(path)?.data === null) {
    for (const name of entries.keys()) if (name.startsWith(`${path}/`)) entries.delete(name);
  }
  entries.delete(path);
}

function setEntry(entries, path, entry, source) {
  const directory = parent(path);
  if (directory && entries.get(directory)?.data !== null) setEntry(entries, directory, source.get(directory), source);
  if (entry.data !== null) removeTree(entries, path);
  entries.set(path, entry);
}

export class AppDataCache {
  #root;
  #name;
  #load;
  #local;
  #flush;
  #closed = false;

  constructor(storage, locks, packageName, stats) {
    if (!/^[A-Za-z0-9_]+(?:\.[A-Za-z0-9_]+)*$/.test(packageName)) throw new TypeError('Invalid app data package');
    this.#root = `/data/user/0/${packageName}`;
    this.#name = `${packageName}.bin`;
    this.locks = locks;
    this.stats = stats;
    this.storage = Promise.resolve().then(() => storage.getDirectory()).catch(() => null);
    this.#load = this.#locked(() => this.#read(true)).catch(() => { ++stats.appDataErrors; });
  }

  #locked(operation) {
    return this.locks?.request(`${archiveDirectory}/${this.#name}`, operation) ?? operation();
  }

  async #read(loadBytes) {
    try {
      const root = await this.storage;
      if (!root) return new Map();
      const directory = await root.getDirectoryHandle(archiveDirectory);
      const handle = await directory.getFileHandle(this.#name);
      const file = await handle.getFile();
      return file.size ? await readAppDataArchive(file, loadBytes).catch(() => {
        ++this.stats.appDataErrors;
        return new Map();
      }) : new Map();
    } catch (error) {
      if (error.name === 'NotFoundError') return new Map();
      throw error;
    }
  }

  async hydrate(module) {
    const entries = await this.#load;
    this.#load = undefined;
    if (this.#closed || !module.FS) return;
    const { FS } = module;
    // Directories can appear in any order after concurrent updates.
    for (const [name, { data }] of entries ?? []) {
      const path = `${this.#root}/${name}`;
      if (data === null) FS.mkdirTree(path);
      else {
        const directory = parent(name);
        FS.mkdirTree(directory ? `${this.#root}/${directory}` : this.#root);
        FS.writeFile(path, data);
        ++this.stats.appDataRestoredFiles;
        this.stats.appDataRestoredBytes += data.byteLength;
      }
    }
    for (const [name, { mode, modified }] of entries ?? []) {
      const path = `${this.#root}/${name}`;
      FS.chmod(path, mode);
      FS.utime(path, modified, modified);
    }
    this.#local = entries ?? new Map();
  }

  flush(module) {
    if (this.#closed || !this.#local) return this.#flush;
    const task = (this.#flush ?? Promise.resolve()).then(() => this.#save(module)).catch(() => {
      ++this.stats.appDataErrors;
    });
    this.#flush = task;
    return task.finally(() => { if (this.#flush === task) this.#flush = undefined; });
  }

  async #save(module) {
    const root = await this.storage;
    if (!root || this.#closed) return;
    module._wa_system_app_sync_data?.();
    const current = snapshot(module.FS, this.#root);
    const removed = [...this.#local.keys()].filter(path => !current.has(path));
    const changed = [...current].filter(([path, entry]) => !unchanged(entry, this.#local.get(path)));
    if (!removed.length && !changed.length) return;
    await this.#locked(async () => {
      if (this.#closed) return;
      const saved = await this.#read();
      for (const path of removed) removeTree(saved, path);
      for (const [path, entry] of changed) setEntry(saved, path, entry, current);
      const directory = await root.getDirectoryHandle(archiveDirectory, { create: true });
      const handle = await directory.getFileHandle(this.#name, { create: true });
      const output = await handle.createWritable();
      let committed = false;
      try {
        await output.write(makeArchive(saved));
        if (this.#closed) return;
        await output.close();
        committed = true;
        this.#local = current;
        ++this.stats.appDataFlushes;
        this.stats.appDataSavedFiles = [...saved.values()].filter(entry => entry.data !== null).length;
      } finally {
        if (!committed) await output.abort().catch(() => {});
      }
    });
  }

  close() {
    this.#closed = true;
    this.#local = this.#load = undefined;
  }
}
