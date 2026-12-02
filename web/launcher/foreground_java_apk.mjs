import { encoder, Memory } from '../surfaceflinger/abi.mjs';
import { createSurfaceFlingerCompositor } from '../surfaceflinger/compositor.mjs';
import { attachAndroidInput, BrowserDocumentPicker } from '../surfaceflinger/input_ime.mjs';
import { PcmAudioOutput } from '../surfaceflinger/mediacodec_bridge.mjs';
import { frameTimeNs, withApkFile } from './abi_helpers.mjs';
import { createApkDexStats, createBootCache } from './boot_cache.mjs';
import { sceneLabels } from './scene_labels.mjs';

const textCapacity = 16 * 1024;
const busy = -16;
const overflow = -75;
const orientations = ['flexible', 'portrait', 'landscape'];

function withBytes(module, bytes, call) {
  if (!(bytes instanceof Uint8Array) || !bytes.byteLength) throw new TypeError('Expected nonempty APK input');
  const pointer = module._malloc(bytes.byteLength) >>> 0;
  if (!pointer) throw new Error(`Could not allocate ${bytes.byteLength} bytes in android_system`);
  try {
    module.HEAPU8.set(bytes, pointer);
    return call(pointer, bytes.byteLength);
  } finally {
    module._free(pointer);
  }
}

function withString(module, text, call) {
  if (typeof text !== 'string' || !text || text.includes('\0')) throw new TypeError('Invalid APK string');
  return withBytes(module, encoder.encode(`${text}\0`), call);
}

// Inspect the APK before handing its canvas to the legacy cube worker.
export function isLegacyCubeApk(module, bytes, packageName) {
  if (module.FS && module._wa_system_apk_is_legacy_cube_file) {
    return withApkFile(module, bytes, path => withString(module, path, file =>
      withString(module, packageName, pkg => {
        const legacy = module._wa_system_apk_is_legacy_cube_file(file, pkg);
        if (legacy < 0) throw new Error(`Could not inspect APK ${packageName} (${legacy})`);
        return legacy === 1;
      })));
  }
  const apk = withBytes(module, bytes, (pointer, length) => module._wa_system_open_apk(pointer, length));
  if (!apk) throw new Error('AOSP could not read the APK manifest');
  try {
    const memory = new Memory(module);
    const info = module._wa_system_apk_info(apk);
    const name = memory.view.getUint32(info, true);
    const end = memory.bytes.indexOf(0, name);
    if (!name || end < 0) throw new Error('APK has no package name');
    const pkg = memory.utf8(name, end - name);
    if (pkg !== packageName) throw new Error(`APK package ${pkg} does not match ${packageName}`);
    const legacy = module._wa_system_apk_is_legacy_cube(apk);
    if (legacy < 0) throw new Error(`Could not inspect APK native libraries (${legacy})`);
    return legacy === 1;
  } finally {
    module._wa_system_close_apk(apk);
  }
}

export class ForegroundActivityAbi {
  #created = false;
  #scratch;
  #scratchCapacity = textCapacity;

  constructor(module) {
    this.module = module;
    this.memory = new Memory(module);
    this.#scratch = module._malloc(textCapacity) >>> 0;
    if (!this.#scratch) throw new Error('Could not allocate the foreground Activity status buffer');
  }

  #call(name, ...args) {
    const operation = this.module[`_wa_system_app_${name}`];
    if (typeof operation !== 'function') throw new Error(`android_system is missing wa_system_app_${name}`);
    return operation(...args);
  }

  #check(name, status) {
    if (status >= 0) return status;
    const length = this.#call('last_error', this.#scratch, textCapacity);
    const detail = length > 0 ? this.memory.refresh().utf8(this.#scratch, length) : '';
    throw new Error(`Foreground Activity ${name} failed (${status})${detail ? ` — ${detail}` : ''}`);
  }

  create({ width, height, densityDpi }, locale) {
    withString(this.module, locale, pointer => this.#check('create',
      this.#call('create', width, height, densityDpi, pointer)));
    this.#created = true;
  }

  load(name, bytes) {
    withBytes(this.module, bytes, (pointer, length) => this.#check(name, this.#call(name, pointer, length)));
  }

  install(name, bytes) {
    if (this.module.FS && this.module._wa_system_app_install_package_catalog_apk_file) {
      withApkFile(this.module, bytes, path => withString(this.module, name, filename =>
        withString(this.module, path, file => this.#check('install_package_catalog_apk_file',
          this.#call('install_package_catalog_apk_file', filename, file)))));
      return;
    }
    withString(this.module, name, filename => withBytes(this.module, bytes, (pointer, length) =>
      this.#check('install_package_catalog_apk', this.#call('install_package_catalog_apk', filename, pointer, length))));
  }

  boot(name, bytes, activity, cache) {
    this.module.waApkDex = { dex: cache?.dex, directory: cache?.dexClasses,
      stats: cache?.stats ?? createApkDexStats() };
    try {
      this.#boot(name, bytes, activity);
    } finally {
      cache?.dexClasses?.closeReader();
    }
  }

  #boot(name, bytes, activity) {
    if (this.module.FS && this.module._wa_system_app_boot_apk_file) {
      withApkFile(this.module, bytes, path => withString(this.module, name, filename =>
        withString(this.module, path, file => {
          const boot = activityName => this.#check('boot_apk_file',
            this.#call('boot_apk_file', filename, file, activityName));
          return activity ? withString(this.module, activity, boot) : boot(0);
        })));
      return;
    }
    withString(this.module, name, filename => withBytes(this.module, bytes, (pointer, length) => {
      const boot = activityName => this.#check('boot_apk', this.#call('boot_apk', filename, pointer, length, activityName));
      return activity ? withString(this.module, activity, boot) : boot(0);
    }));
  }

  resize({ width, height, densityDpi }) {
    this.#check('resize', this.#call('resize', width, height, densityDpi));
  }

  tick(timestamp) {
    const status = this.#call('tick', frameTimeNs(timestamp));
    if (status === busy) return false;
    this.#check('tick', status);
    return true;
  }

  pumpWorkers() { return this.#check('pump_workers', this.#call('pump_workers')); }

  queueFrame(timestamp) { this.module._wa_system_app_queue_frame?.(frameTimeNs(timestamp)); }

  async tickAsync(timestamp) {
    if (!this.module._wa_system_app_tick_async) return this.tick(timestamp);
    const status = await this.#call('tick_async', frameTimeNs(timestamp));
    return status !== busy && this.#check('tick', status) >= 0;
  }

  async pumpWorkersAsync() {
    if (!this.module._wa_system_app_pump_workers_async) return this.pumpWorkers();
    return this.#check('pump_workers', await this.#call('pump_workers_async'));
  }

  frameInfo() {
    const p = this.#scratch;
    this.#check('frame_info', this.#call('frame_info', p));
    const memory = this.memory.refresh();
    const flags = memory.u32(p);
    return {
      finishing: !!(flags & 1), imeFocused: !!(flags & 2), videoActive: !!(flags & 4),
      mainThreadWaiting: !!(flags & 8), orientation: orientations[memory.u32(p + 4)],
      inputEventsProcessed: memory.u32(p + 8), frames: memory.u32(p + 12), activityRevision: memory.u32(p + 16),
    };
  }

  sendBack() { return this.#check('send_back', this.#call('send_back')) === 1; }
  get scene() { return this.#call('sf_ctx'); }

  readWebViewFile(id, url) {
    return withString(this.module, url, address => {
      const length = this.#call('read_webview_file', id, address, 0, 0);
      if (length < 0) return null;
      if (!length) return new Uint8Array();
      const output = this.module._malloc(length) >>> 0;
      if (!output) throw new Error('Could not allocate WebView file buffer');
      try {
        if (this.#call('read_webview_file', id, address, output, length) !== length) return null;
        return this.memory.refresh().bytes.slice(output, output + length);
      } finally {
        this.module._free(output);
      }
    });
  }

  documentRequest() {
    const length = this.module._wa_document_picker_request?.(this.scene, this.#scratch, textCapacity);
    if (!length || length < 0) return null;
    const [id, multiple, ...types] = this.memory.refresh().utf8(this.#scratch, length).split('\n');
    return { id: Number(id), multiple: multiple === '1', types };
  }

  async stageDocument(id, index, file, signal) {
    const { FS } = this.module;
    const directory = `/__wa_documents/${id}/${index}`;
    const name = file.name.replace(/[/\\\0]/g, '_');
    const path = `${directory}/${!name || name === '.' || name === '..' ? 'document' : name}`;
    FS.mkdirTree(directory);
    try {
      const output = FS.open(path, 'w');
      try {
        for await (const chunk of file.stream()) {
          signal.throwIfAborted();
          FS.write(output, chunk, 0, chunk.byteLength);
        }
      } finally {
        FS.close(output);
      }
      signal.throwIfAborted();
      withString(this.module, path, address => withString(this.module,
        file.type || 'application/octet-stream', mime => {
          const status = this.module._wa_document_picker_stage(this.scene, id, address, mime);
          if (status < 0) throw new Error(`Could not mount selected document (${status})`);
        }));
    } finally {
      if (FS.analyzePath(path).exists) FS.unlink(path);
      FS.rmdir(directory);
    }
  }

  finishDocument(id, accepted) {
    return this.module._wa_document_picker_complete(this.scene, id, accepted);
  }

  state() {
    let length = this.#call('state_json', this.#scratch, this.#scratchCapacity);
    while (length === overflow) {
      const capacity = this.#scratchCapacity * 2;
      const scratch = capacity <= 0xffffffff && this.module._malloc(capacity) >>> 0;
      if (!scratch) throw new Error('Could not grow the foreground Activity status buffer');
      this.module._free(this.#scratch);
      this.#scratch = scratch;
      this.#scratchCapacity = capacity;
      length = this.#call('state_json', scratch, capacity);
    }
    this.#check('state_json', length);
    const state = JSON.parse(this.memory.refresh().utf8(this.#scratch, length));
    const stats = this.module.waApkDex?.stats;
    if (stats) {
      state.loadedDexFiles = stats.loadedDexFiles;
      state.loadedDexBytes = stats.loadedDexBytes;
    }
    return state;
  }

  dispose() {
    try {
      if (this.#created) this.#call('destroy');
    } finally {
      this.#release();
    }
  }

  async disposeAsync() {
    if (!this.module._wa_system_app_destroy_async) return this.dispose();
    try {
      if (this.#created) await this.#call('destroy_async');
    } finally {
      this.#release();
    }
  }

  #release() {
    if (this.#scratch) this.module._free(this.#scratch);
    delete this.module.waApkDex;
    this.#created = false;
    this.#scratch = 0;
  }
}

export function bootForegroundActivity(module, { assets, packages, size, locale, launch, source, cache }) {
  if (cache?.jit) module.waJitCache = cache.jit;
  const abi = new ForegroundActivityAbi(module);
  try {
    abi.create(size, locale);
    abi.load('load_framework_dex', assets.frameworkDex);
    if (assets.fallbackDex) abi.load('load_framework_fallback_dex', assets.fallbackDex);
    abi.load('set_framework_res_apk', assets.resources);
    for (const [name, data] of packages ?? []) {
      // boot_apk adds the active APK to the catalog with its application resources.
      if (name !== launch.apkName) abi.install(name, data);
    }
    abi.boot(launch.apkName, source, launch.activity, cache);
    const state = abi.state();
    if (state.package !== launch.package) throw new Error('Foreground Activity package does not match the launch');
    return { abi, state };
  } catch (error) {
    abi.dispose();
    throw error;
  }
}

export function createForegroundSurface(surface, launch) {
  const doc = surface.ownerDocument;
  const host = doc.createElement('div');
  Object.assign(host.style, { position: 'absolute', inset: '0', overflow: 'hidden' });
  const canvas = doc.createElement('canvas');
  canvas.tabIndex = 0;
  canvas.setAttribute('aria-label', launch.label || launch.activity);
  Object.assign(canvas.style, { position: 'absolute', inset: '0', width: '100%', height: '100%', objectFit: 'fill' });
  host.append(canvas);
  surface.replaceChildren(host);
  return { host, canvas };
}

export function foregroundViewport(size, orientation) {
  const { width, height } = size;
  if (orientation === 'portrait' && width > height)
    return { ...size, width: Math.max(1, Math.round(height * height / width)) };
  if (orientation === 'landscape' && height > width)
    return { ...size, height: Math.max(1, Math.round(width * width / height)) };
  return size;
}

export async function waitForForegroundViewport(surface, viewport, signal) {
  if (signal.aborted) return;
  const size = viewport();
  if (size.width && size.height) return size;
  return new Promise(resolve => {
    const observer = new ResizeObserver(() => {
      const size = viewport();
      if (!size.width || !size.height) return;
      observer.disconnect();
      signal.removeEventListener('abort', abort);
      resolve(size);
    });
    const abort = () => {
      observer.disconnect();
      resolve();
    };
    signal.addEventListener('abort', abort, { once: true });
    observer.observe(surface);
  });
}

export function centerForegroundSurface(host, viewport, size) {
  if (!viewport.width || !viewport.height) return;
  const x = Math.max(0, 50 * (1 - size.width / viewport.width));
  const y = Math.max(0, 50 * (1 - size.height / viewport.height));
  const inset = x === y ? `${x}%` : `${y}% ${x}%`;
  if (host.style.inset !== inset) host.style.inset = inset;
}

export class ForegroundJavaApk {
  #abi;
  #cache;
  #compositor;
  #input;
  #audio;
  #activation = new AbortController();
  #documents;
  #documentError;
  #host;
  #creating;
  #size;
  #state;
  #frameTime = 0;
  #framePending = false;
  #tap;
  #shutdown;
  #closed = false;
  #finishPending = false;
  #ready = false;

  constructor(options) { this.options = options; }

  async start(bytes) {
    const { loadSystem, launcherModule, assets, packages, surface, launch, viewport, locale, backend } = this.options;
    const cache = this.#cache = createBootCache(launch.package, bytes, { appData: true });
    const module = await loadSystem();
    await cache.hydrate(module);
    if (this.#closed) return;
    if (module === launcherModule) throw new Error('The foreground Activity requires an isolated android_system instance');
    this.#size = await waitForForegroundViewport(surface, viewport, this.#activation.signal);
    if (this.#closed) return;
    const { abi, state } = bootForegroundActivity(module, {
      assets, packages, size: this.#size, locale, launch, source: bytes, cache,
    });
    this.#abi = abi;
    this.#state = state;

    const { host, canvas } = createForegroundSurface(surface, launch);
    this.#size = foregroundViewport(this.#size, state.orientation);
    centerForegroundSurface(host, viewport(), this.#size);
    this.#host = host;
    this.#audio = new PcmAudioOutput(module);
    for (const event of ['pointerdown', 'pointerup', 'keydown']) {
      host.addEventListener(event, () => this.#audio.unlock(), { signal: this.#activation.signal });
    }
    this.#documents = new BrowserDocumentPicker(host, (id, files, signal) => this.#finishDocuments(id, files, signal));
    this.#creating = createSurfaceFlingerCompositor({
      module, scene: abi.scene, canvas, webviewHost: host,
      viewport: () => foregroundViewport(viewport(), this.#state.orientation), preferredBackend: backend,
      readWebViewFile: (id, url) => abi.readWebViewFile(id, url),
      onVsync: () => this.#tick(),
      onPresented: () => cache.scheduleFlush(module, () => this.#state.videoActive || this.#compositor.codec.playing),
      onError: error => { if (!this.#closed) this.options.onError(error); },
      onCanvasChanged: next => { if (this.#input && !this.#closed) this.#bindInput(next); },
    });
    try {
      this.#compositor = await this.#creating;
    } finally {
      this.#creating = undefined;
    }
    if (this.#closed) return;
    this.#bindInput(this.#compositor.canvas);
    this.#compositor.start();
  }

  #bindInput(canvas) {
    this.#input?.dispose();
    this.#input = attachAndroidInput(canvas, this.#compositor.input, {
      viewport: () => this.#size,
      onPointerUp: (x, y, distance) => { if (distance <= 12) this.#tap = { x, y }; },
    });
    this.#input.editor.setAttribute('aria-label', 'Android text input');
    if (this.#ready) canvas.focus({ preventScroll: true });
  }

  #tick() {
    const { onFinish, onReady } = this.options;
    const { width, height, dpi: densityDpi } = this.#compositor;
    const size = { width, height, densityDpi };
    if (size.width !== this.#size.width || size.height !== this.#size.height || size.densityDpi !== this.#size.densityDpi) {
      this.#abi.resize(size);
    }
    this.#size = size;
    centerForegroundSurface(this.#host, this.options.viewport(), size);
    const now = performance.now();
    if (Number.isFinite(now)) this.#frameTime = Math.max(this.#frameTime, now);
    const retryingFrame = this.#framePending;
    this.#framePending = !this.#abi.tick(this.#frameTime);
    if (this.#framePending) return;
    this.#state = this.#abi.state();
    if (this.#state.finishing) {
      if (!this.#finishPending) {
        this.#finishPending = true;
        queueMicrotask(() => { if (!this.#closed) onFinish(); });
      }
      return;
    }
    const document = this.#abi.documentRequest();
    if (document) this.#documents.present(document);
    // Publishing a pending frame skips input dispatch. The next tick consumes queued taps.
    if (!retryingFrame) {
      if (this.#tap && this.#state.imeFocused) this.#input.focusIME(this.#tap.x, this.#tap.y);
      else if (!this.#state.imeFocused) this.#input.blurIME();
      this.#tap = undefined;
    }
    if (!this.#ready) {
      this.#ready = true;
      onReady();
      if (!this.#closed) this.#compositor.canvas.focus({ preventScroll: true });
    }
  }

  async #finishDocuments(id, files, signal) {
    this.#documentError = undefined;
    let accepted = false;
    try {
      for (const [index, file] of files.entries()) await this.#abi.stageDocument(id, index, file, signal);
      accepted = files.length > 0;
    } catch (error) {
      if (!signal.aborted) this.#documentError = error.message;
    }
    if (!signal.aborted && !this.#closed) this.#abi.finishDocument(id, accepted);
  }

  sendBack() {
    return this.#ready && !this.#closed && (this.#documents.cancel() || this.#abi.sendBack());
  }

  stats() {
    return { ...this.#compositor?.stats(), ...this.#state, ...this.#cache?.stats,
      ...this.#audio?.stats(), document_error: this.#documentError };
  }

  labels() { return this.#ready && !this.#closed ? sceneLabels(this.#abi.module, this.#abi.scene) : []; }

  pixels() { return this.#ready && !this.#closed ? this.#compositor.pixels() : null; }

  holdFrame() { this.#compositor?.stop(); }

  close() {
    if (this.#closed) return this.#shutdown;
    this.#closed = true;
    this.#activation?.abort();
    this.#audio?.dispose();
    this.#documents?.dispose();
    this.#host?.remove();
    if (this.#creating) {
      this.#shutdown = this.#creating.catch(() => {}).then(() => this.#dispose());
      return this.#shutdown;
    }
    this.#shutdown = this.#dispose();
    return this.#shutdown;
  }

  async #dispose() {
    const abi = this.#abi, compositor = this.#compositor, input = this.#input;
    const cache = this.#cache;
    cache?.stopScheduling();
    this.#cache = undefined;
    this.#abi = this.#compositor = this.#input = this.#host = this.#state = this.#tap = undefined;
    try {
      input?.dispose();
    } finally {
      try {
        compositor?.dispose();
      } finally {
        try {
          abi?.dispose();
        } finally {
          try {
            if (abi) await cache?.flush(abi.module, { required: true });
          } finally {
            cache?.close();
          }
        }
      }
    }
  }
}
