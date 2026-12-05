import { WorkerClient } from '../workers/worker_rpc.mjs';

const archiveDirectory = 'wa-app-data-v1';
const maxFileBytes = 64 * 1024 * 1024;
const largeFileBytes = 4 * 1024 * 1024;
const maxSharedArchiveBytes = 16 * 1024 * 1024;
const archiveChunkBytes = 1024 * 1024;
const oversized = Symbol('oversized app data file');
const cacheDirectories = new Set(['cache', 'code_cache', 'code cache', 'gpucache']);
const encoder = new TextEncoder();
const decoder = new TextDecoder('utf-8', { fatal: true });
const persistenceRequested = new WeakSet();

function requestPersistence(storage) {
  if (!storage || persistenceRequested.has(storage)) return;
  persistenceRequested.add(storage);
  void Promise.resolve().then(() => storage.persist?.()).catch(() => {});
}

// StorageManager.persist() is exposed on Window. The launcher can save from a worker.
if (typeof window !== 'undefined') {
  void Promise.resolve().then(() => requestPersistence(navigator.storage)).catch(() => {});
}

function parent(path) {
  const slash = path.lastIndexOf('/');
  return slash < 0 ? '' : path.slice(0, slash);
}

async function readArchiveIndex(file) {
  if (file.size < 4) throw new Error('Missing app data header');
  const header = new DataView(await file.slice(0, 4).arrayBuffer());
  const dataStart = 4 + header.getUint32(0, true);
  if (dataStart > file.size) throw new Error('Truncated app data header');
  const manifest = JSON.parse(decoder.decode(await file.slice(4, dataStart).arrayBuffer()));
  const entries = new Map();
  let offset = dataStart;
  for (const [name, size, mode, modified] of manifest) {
    if (typeof name !== 'string' || name.includes('\0') || name.split('/').some(part => !part || part === '.' || part === '..') ||
        entries.has(name) || !Number.isInteger(size) || size < -1 || size > maxFileBytes || size > file.size - offset ||
        !Number.isInteger(mode) || mode < 0 || mode > 0o777 || !Number.isSafeInteger(modified)) {
      throw new Error('Invalid app data entry');
    }
    const data = size < 0 ? null : { offset, size };
    entries.set(name, { mode, modified, data });
    offset += Math.max(0, size);
  }
  if (offset !== file.size || [...entries.keys()].some(name => parent(name) && entries.get(parent(name))?.data !== null)) {
    throw new Error('Invalid app data directory');
  }
  return entries;
}

export async function readAppDataArchive(file, loadBytes = false, include) {
  const entries = await readArchiveIndex(file);
  if (loadBytes && !include) {
    // File offsets are contiguous. Restore groups of small files with one
    // OPFS read and give larger files their own backing buffer.
    const batch = [];
    let start, end;
    const readBatch = async () => {
      const bytes = new Uint8Array(await file.slice(start, end).arrayBuffer());
      for (const entry of batch) {
        const { offset, size } = entry.data;
        entry.data = bytes.subarray(offset - start, offset - start + size);
      }
      batch.length = 0;
    };
    for (const entry of entries.values()) {
      if (!entry.data) continue;
      const { offset, size } = entry.data;
      if (!size) {
        entry.data = new Uint8Array();
        continue;
      }
      if (batch.length && offset + size - start > maxSharedArchiveBytes) await readBatch();
      if (!batch.length) start = offset;
      batch.push(entry);
      end = offset + size;
    }
    if (batch.length) await readBatch();
    return entries;
  }
  for (const [name, entry] of entries) {
    if (include && !include(name)) {
      entries.delete(name);
    } else if (entry.data) {
      const { offset, size } = entry.data;
      const slice = file.slice(offset, offset + size);
      entry.data = loadBytes ? new Uint8Array(await slice.arrayBuffer()) : slice;
    }
  }
  return entries;
}

function makeArchive(entries, previous) {
  const manifest = [];
  const payload = [];
  let start, end;
  const appendSavedRange = () => {
    if (start !== undefined) payload.push(previous.slice(start, end));
    start = end = undefined;
  };
  for (const [name, { mode, modified, data }] of entries) {
    const size = data?.size ?? data?.byteLength ?? -1;
    manifest.push([name, size, mode, modified]);
    if (size <= 0) continue;
    if (data.offset !== undefined) {
      // Copy contiguous unchanged bytes with one OPFS-backed Blob slice.
      if (end !== data.offset) {
        appendSavedRange();
        start = data.offset;
      }
      end = data.offset + size;
    } else {
      appendSavedRange();
      payload.push(data);
    }
  }
  appendSavedRange();
  const metadata = encoder.encode(JSON.stringify(manifest));
  const header = new Uint8Array(4);
  new DataView(header.buffer).setUint32(0, metadata.byteLength, true);
  return new Blob([header, metadata, ...payload]);
}

function trackChanges(FS, mark) {
  const hooks = [];
  function after(method, changed) {
    const original = FS[method];
    if (!original) return;
    const wrapper = FS[method] = function (...args) {
      const result = original.apply(this, args);
      changed(result, ...args);
      return result;
    };
    hooks.push(() => { if (FS[method] === wrapper) FS[method] = original; });
  }
  const markNode = node => mark(FS.getPath(node));
  const canonical = path => FS.lookupPath(path, { noent_okay: true }).path;
  after('mknod', markNode);
  after('doSetAttr', (_, stream, node, attr) => {
    if (attr.size !== undefined || attr.mode !== undefined || attr.mtime !== undefined) markNode(node ?? stream.node);
  });
  after('write', (bytes, stream) => { if (bytes && FS.isFile(stream.node.mode)) markNode(stream.node); });
  after('msync', (status, stream, _buffer, _offset, length, flags) => {
    if (status === 0 && length && !(flags & 2)) markNode(stream.node);
  });
  // Resolve parent symlinks (including /data/data) and track both sides of a
  // move. The tracked path of an open descriptor comes from its current node.
  after('rename', (_, from, to) => {
    mark(canonical(from), true);
    mark(canonical(to), true);
  });
  after('unlink', (_, path) => mark(canonical(path), true));
  after('rmdir', (_, path) => mark(canonical(path), true));
  return () => { for (const undo of hooks) undo(); };
}

function readEntry(FS, path, snapshot = false) {
  const node = FS.analyzePath(path, true).object;
  if (!node) return;
  const { mode, size, mtime } = FS.lstat(path);
  const directory = FS.isDir(mode) && !cacheDirectories.has(path.split('/').at(-1).toLowerCase());
  if (directory) return { mode: mode & 0o777, modified: mtime.getTime(), data: null };
  if (!FS.isFile(mode)) return;
  if (size > maxFileBytes) return oversized;
  let data;
  if (snapshot && size > largeFileBytes) {
    // Take one immutable copy. Blob storage is shared when the writer worker receives it.
    const contents = node.contents;
    const bytes = contents instanceof Uint8Array && contents.buffer instanceof ArrayBuffer && size <= contents.length
      ? contents.subarray(0, size) : FS.readFile(path);
    data = new Blob([bytes]);
  } else data = FS.readFile(path);
  return { mode: mode & 0o777, modified: mtime.getTime(), data };
}

function captureChanges(FS, root, dirty, local) {
  const entries = new Map();
  const removed = new Set();
  const skipped = new Set();
  const visited = new Set();
  const read = path => {
    if (visited.has(path)) return entries.get(path);
    visited.add(path);
    const entry = readEntry(FS, `${root}/${path}`, true);
    if (entry === oversized) {
      skipped.add(path);
      return;
    }
    if (entry) entries.set(path, entry);
    else if (local.has(path)) removed.add(path);
    return entry;
  };
  for (const [path, recursive] of dirty) {
    const entry = path ? read(path) : null;
    if (recursive) {
      const prefix = path ? `${path}/` : '';
      const pending = (entry?.data === null || !path && FS.isDir(FS.analyzePath(root, true).object?.mode))
        ? [path] : [];
      while (pending.length) {
        const dir = pending.pop();
        for (const name of FS.readdir(dir ? `${root}/${dir}` : root)) {
          if (name === '.' || name === '..') continue;
          const child = dir ? `${dir}/${name}` : name;
          if (read(child)?.data === null) pending.push(child);
        }
      }
      if (entry?.data === null || !entry)
        for (const name of local.keys()) {
          if (name.startsWith(prefix) && !entries.has(name) && !skipped.has(name)) removed.add(name);
        }
    }
    if (entry) for (let dir = parent(path); dir; dir = parent(dir)) read(dir);
  }
  const changed = [...entries].filter(([path, entry]) => !unchanged(entry, local.get(path)));
  return { entries, removed, changed, skipped };
}

function isPreference(path) {
  const parts = path.split('/');
  return parts[0] === 'shared_prefs' || parts.includes('keva');
}

function unchanged(a, b) {
  if (!b || a.mode !== b.mode) return false;
  if (a.data === null) return b.data === null;
  if (a.modified !== b.modified || a.data.byteLength === undefined || a.data.byteLength !== b.data?.byteLength)
    return false;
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

function largeFileMetadata(entry) {
  const size = entry.data?.size ?? entry.data?.byteLength;
  return size > largeFileBytes ? { ...entry, data: { size } } : entry;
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
  // Append changed files after the existing archive ranges.
  entries.set(path, entry);
}

function withArchiveLock(locks, name, operation, mode = 'exclusive') {
  return locks?.request(`${archiveDirectory}/${name}`, { mode }, operation) ?? operation();
}

async function readStoredArchive(root, name, read) {
  try {
    const directory = await root.getDirectoryHandle(archiveDirectory);
    const handle = await directory.getFileHandle(name);
    const file = await handle.getFile();
    if (file.size) {
      try { return { entries: await read(file), file, corrupt: false }; }
      catch { return { entries: new Map(), corrupt: true }; }
    }
  } catch (error) {
    if (error.name !== 'NotFoundError') throw error;
  }
  return { entries: new Map(), corrupt: false };
}

export function inspectSavedAppData(packageName, inspect, include) {
  const name = `${packageName}.bin`;
  return withArchiveLock(navigator.locks, name, async () => {
    const root = await navigator.storage.getDirectory();
    const { entries } = await readStoredArchive(root, name, file => readAppDataArchive(file, false, include));
    return inspect(entries);
  }, 'shared');
}

export function saveAppDataArchive({ root, name, entries, removed, changed }, locks, closed = () => false) {
  return withArchiveLock(locks, name, async () => {
    if (closed()) return;
    const { entries: saved, file, corrupt } = await readStoredArchive(root, name, readArchiveIndex);
    for (const path of removed) removeTree(saved, path);
    for (const [path, entry] of changed) setEntry(saved, path, entry, entries);
    const directory = await root.getDirectoryHandle(archiveDirectory, { create: true });
    const handle = await directory.getFileHandle(name, { create: true });
    const output = await handle.createWritable();
    let committed = false;
    try {
      const archive = makeArchive(saved, file);
      if (archive.size <= largeFileBytes) await output.write(archive);
      else for (let offset = 0; offset < archive.size; offset += archiveChunkBytes) {
        if (closed()) return;
        await output.write(archive.slice(offset, offset + archiveChunkBytes));
      }
      if (closed()) return;
      await output.close();
      committed = true;
      let files = 0;
      for (const entry of saved.values()) if (entry.data !== null) ++files;
      return { files, corrupt };
    } finally {
      if (!committed) await output.abort().catch(() => {});
    }
  });
}

function protectArchiveContents(streamOps, archives) {
  const { write, msync } = streamOps;
  const detach = (node, length, position) => {
    const bytes = node.contents;
    // MEMFS reallocates on growth and on truncate. A writable mmap of these
    // off-heap bytes is copied into Wasm memory and writes back through msync.
    if (length && node.usedBytes && position + length <= bytes.length && archives.has(bytes.buffer)) {
      node.contents = bytes.slice();
    }
  };
  const writeCow = streamOps.write = function (stream, buffer, offset, length, position, canOwn) {
    // A write cannot transfer ownership of another view into an archive.
    canOwn &&= !archives.has(buffer.buffer);
    if (!canOwn) detach(stream.node, length, position);
    return write.call(this, stream, buffer, offset, length, position, canOwn);
  };
  function syncCow(stream, buffer, offset, length, flags) {
    detach(stream.node, length, offset);
    return msync.call(this, stream, buffer, offset, length, flags);
  }
  if (msync) streamOps.msync = syncCow;
  return () => {
    if (streamOps.write === writeCow) streamOps.write = write;
    if (streamOps.msync === syncCow) streamOps.msync = msync;
  };
}

function restoreAppData(FS, root, entries, stats) {
  const directories = new Map();
  const archives = new WeakSet();
  const unprotect = new Map();
  const memfs = typeof FS.nodePermissions === 'function' && FS.root?.mount?.type;
  const directoryNode = name => {
    const cached = directories.get(name);
    if (cached !== undefined) return cached;
    const path = name ? `${root}/${name}` : root;
    FS.mkdirTree(path);
    const node = memfs && FS.lookupPath(path, { follow: true }).node;
    const directory = node?.mount?.type === memfs && node?.node_ops?.mknod && node.contents &&
      FS.isDir(node.mode) ? node : null;
    directories.set(name, directory);
    return directory;
  };
  const setMetadata = (node, mode, modified) => {
    node.mode = (node.mode & ~0o7777) | mode;
    node.atime = node.mtime = modified;
    node.ctime = Date.now();
  };
  const deferred = [];
  for (const [name, { data, mode, modified }] of entries) {
    if (data === null) {
      // Creating a child changes its parent's timestamps and needs write permission.
      deferred.push([name, directoryNode(name), mode, modified]);
      continue;
    }
    const directory = parent(name);
    const dir = directoryNode(directory);
    const basename = name.slice(directory ? directory.length + 1 : 0);
    const existing = dir && Object.hasOwn(dir.contents, basename) ? dir.contents[basename] : undefined;
    if (dir && basename !== '__proto__' && !FS.nodePermissions(dir, existing ? 'x' : 'wx') &&
        (!existing || FS.isFile(existing.mode) && !FS.nodePermissions(existing, 'w'))) {
      const file = existing ?? dir.node_ops.mknod(dir, basename, 0o100000 | mode, 0);
      const streamOps = file.stream_ops;
      if (!unprotect.has(streamOps)) unprotect.set(streamOps, protectArchiveContents(streamOps, archives));
      archives.add(data.buffer);
      file.contents = data;
      file.usedBytes = data.byteLength;
      setMetadata(file, mode, modified);
    } else {
      FS.writeFile(`${root}/${name}`, data);
      deferred.push([name, null, mode, modified]);
    }
    ++stats.appDataRestoredFiles;
    stats.appDataRestoredBytes += data.byteLength;
  }
  for (const [name, node, mode, modified] of deferred) {
    if (node) setMetadata(node, mode, modified);
    else {
      const path = `${root}/${name}`;
      FS.chmod(path, mode);
      FS.utime(path, modified, modified);
    }
  }
  return () => { for (const undo of unprotect.values()) undo(); };
}

export class AppDataCache {
  #root;
  #name;
  #load;
  #local;
  #dirty = new Map();
  #watch;
  #untrack;
  #flush;
  #writer;
  #closed = false;

  constructor(storage, locks, packageName, stats) {
    if (!/^[A-Za-z0-9_]+(?:\.[A-Za-z0-9_]+)*$/.test(packageName)) throw new TypeError('Invalid app data package');
    this.#root = `/data/user/0/${packageName}`;
    this.#name = `${packageName}.bin`;
    this.locks = locks;
    this.stats = stats;
    requestPersistence(storage);
    this.storage = Promise.resolve().then(() => storage.getDirectory()).catch(() => null);
    this.#load = withArchiveLock(locks, this.#name, async () => {
      const root = await this.storage;
      if (!root) return;
      const { entries, corrupt } = await readStoredArchive(root, this.#name, file => readAppDataArchive(file, true));
      if (corrupt) ++stats.appDataErrors;
      return entries;
    }, 'shared').catch(() => { ++stats.appDataErrors; });
  }

  async hydrate(module, watch) {
    const entries = await this.#load;
    this.#load = undefined;
    if (this.#closed || !module.FS) return;
    const { FS } = module;
    const unprotect = entries?.size ? restoreAppData(FS, this.#root, entries, this.stats) : undefined;
    this.#local = entries ?? new Map();
    if (watch) {
      const files = new Map([...this.#local].filter(([path]) => watch.includes(path)));
      if (!watch.onChange(files, true)) this.#watch = { ...watch, files, dirty: new Set(), syncing: false };
    }
    for (const [name, entry] of this.#local) this.#local.set(name, largeFileMetadata(entry));
    const untrack = trackChanges(FS, (path, recursive) => {
      const relative = path.startsWith(`${this.#root}/`) ? path.slice(this.#root.length + 1) : '';
      if (!relative && !(recursive && (path === this.#root || this.#root.startsWith(`${path}/`)))) return;
      if (relative.split('/').some(part => cacheDirectories.has(part.toLowerCase()))) return;
      this.#dirty.set(relative, recursive || this.#dirty.get(relative) || false);
      if (!this.#watch) return;
      const { files, dirty, includes } = this.#watch;
      if (includes(relative)) dirty.add(relative);
      if (recursive) {
        for (const name of files.keys()) {
          if (!relative || name.startsWith(`${relative}/`)) dirty.add(name);
        }
      }
    });
    module.waAppDataIsPreference = path => {
      if (!path.startsWith(`${this.#root}/`)) return false;
      const relative = path.slice(this.#root.length + 1);
      return this.#watch?.syncing ? this.#watch.includes(relative) : isPreference(relative);
    };
    this.#untrack = () => {
      untrack();
      unprotect?.();
      delete module.waAppDataIsPreference;
    };
  }

  pollWatchedFiles(module) {
    const watch = this.#watch;
    if (!watch) return;
    // Publish just the watched mmap files to MEMFS. Reading live bytes does
    // not consume dirty entries or wait for the OPFS archive lock.
    watch.syncing = true;
    try { module._wa_system_app_sync_preferences?.(); }
    finally { watch.syncing = false; }
    if (!watch.dirty.size) return;
    let changed = false;
    for (const name of watch.dirty) {
      const read = readEntry(module.FS, `${this.#root}/${name}`);
      const current = read?.data ? read : undefined;
      const previous = watch.files.get(name);
      if (current ? unchanged(current, previous) : !previous) continue;
      if (current) watch.files.set(name, current);
      else watch.files.delete(name);
      changed = true;
    }
    watch.dirty.clear();
    if (changed) watch.onChange(watch.files, false);
  }

  flush(module, { preferencesOnly = false, required = false } = {}) {
    if (this.#closed || !this.#local) return this.#flush;
    if (preferencesOnly && !module._wa_system_app_sync_preferences &&
        ![...this.#dirty.keys()].some(isPreference)) return this.#flush;
    const save = (this.#flush ?? Promise.resolve()).then(() => this.#save(module, preferencesOnly, required));
    const task = save.catch(() => {
      if (!this.#closed) ++this.stats.appDataErrors;
    });
    this.#flush = task;
    void task.then(() => { if (this.#flush === task) this.#flush = undefined; });
    return required ? save : task;
  }

  async #save(module, preferencesOnly, required) {
    const root = await this.storage;
    if (this.#closed) return;
    if (!root) {
      if (required) throw new Error('App data storage is unavailable');
      return;
    }
    // Shared mmap writes become filesystem changes when the guest syncs them.
    if (preferencesOnly) module._wa_system_app_sync_preferences?.();
    else module._wa_system_app_sync_data?.();
    const dirty = new Map();
    for (const [name, recursive] of this.#dirty) {
      if (preferencesOnly && !isPreference(name)) continue;
      dirty.set(name, recursive);
      this.#dirty.delete(name);
    }
    if (!dirty.size) return;
    try {
      const { entries, removed, changed, skipped } = captureChanges(module.FS, this.#root, dirty, this.#local);
      if (skipped.size) this.stats.appDataErrors += skipped.size;
      if (!removed.size && !changed.length) return;
      if (!this.#writer && typeof Worker === 'function') {
        try { this.#writer = new WorkerClient(new URL('./app_data_worker.mjs', import.meta.url), 'app-data'); }
        catch { /* Worker creation is optional in restricted embeddings. */ }
      }
      const changes = { root, name: this.#name, entries, removed, changed };
      let saved;
      if (this.#writer) {
        try {
          saved = await this.#writer.request('save', changes);
        } catch {
          if (this.#closed) return;
          this.#writer.close();
          this.#writer = undefined;
        }
      }
      saved ??= await saveAppDataArchive(changes, this.locks, () => this.#closed);
      if (!saved || this.#closed) return;
      for (const path of removed) removeTree(this.#local, path);
      for (const [path, entry] of changed) this.#local.set(path, largeFileMetadata(entry));
      ++this.stats.appDataFlushes;
      if (saved.corrupt) ++this.stats.appDataErrors;
      this.stats.appDataSavedFiles = saved.files;
    } catch (error) {
      if (!this.#closed) {
        for (const [name, recursive] of dirty) this.#dirty.set(name, recursive || this.#dirty.get(name) || false);
      }
      throw error;
    }
  }

  close() {
    this.#closed = true;
    this.#writer?.close();
    this.#untrack?.();
    this.#dirty.clear();
    this.#watch = undefined;
    this.#local = this.#load = undefined;
  }
}
