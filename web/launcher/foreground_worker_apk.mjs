import { Memory } from '../surfaceflinger/abi.mjs';
import { CompositorClient, CompositorOutput } from '../surfaceflinger/compositor_client.mjs';
import { PcmAudioOutput } from '../surfaceflinger/mediacodec_bridge.mjs';
import { AndroidInputWriter, attachAndroidInput } from '../surfaceflinger/input_ime.mjs';
import { BrowserIframeWebViewProvider } from '../surfaceflinger/webview_iframe.mjs';
import { hostWorkers } from '../workers/worker_host.mjs';
import { WorkerClient } from '../workers/worker_rpc.mjs';
import { apkStagingDirectory } from './assets.mjs';
import { deriveApkKey } from './boot_cache.mjs';
import { douyinPackageName, readDouyinRateSettings, usesHardwareDecoder } from './douyin_rate_settings.mjs';
import { centerForegroundSurface, createForegroundSurface, foregroundViewport,
  waitForForegroundViewport } from './foreground_java_apk.mjs';
import { closeNetworkTransport } from './net_bridge_protocol.mjs';

const workerUrl = new URL('./foreground_worker.mjs', import.meta.url);
const douyinConsentTitles = new Set(['个人信息保护指引', '用户协议及隐私保护']);

function hasDouyinConsentPrompt(session) {
  return session.labels().some(({ text }) => douyinConsentTitles.has(text));
}

export function createForegroundWorkerApk(options) {
  if (options.launch.package === douyinPackageName) return new DouyinForegroundApk(options);
  return new ForegroundWorkerApk(options);
}

class DouyinForegroundApk {
  #session;
  #closed = false;
  #ready = false;
  #initialSettings;
  #observeSettings = true;
  #checkingSettings = false;
  #checkedFlushes = 0;

  constructor(options) { this.options = options; }

  start(blob) {
    if (this.#closed) return;
    this.#initialSettings = readDouyinRateSettings().catch(() => null);
    return this.#open(blob, true);
  }

  #open(blob, observeSettings) {
    const session = this.#session = new ForegroundWorkerApk({
      ...this.options,
      // Douyin's framework, native libraries and guest mappings outgrow the default fixed heap.
      initialMemory: this.options.initialMemory ?? 3840 * 1024 * 1024,
      onReady: () => {
        if (this.#ready) return;
        this.#ready = true;
        this.options.onReady();
      },
      onState: observeSettings ? state => this.#checkRateSettings(session, blob, state) : undefined,
      onContentPointerDown: observeSettings ? () => {
        if (!hasDouyinConsentPrompt(session)) this.#observeSettings = false;
      } : undefined,
    });
    return session.start(blob);
  }

  #canApplySettings(session, state) {
    // Leave the first-launch consent flow in the original guest.
    return this.#observeSettings && this.#ready && state && !state.finishing && !state.inputModal &&
      (state.appDataRestoredFiles > 0 || state.inputEventsProcessed > 0) && !hasDouyinConsentPrompt(session);
  }

  #checkRateSettings(session, blob, state) {
    if (!this.#observeSettings || this.#closed || this.#checkingSettings) return;
    const flushes = state.appDataFlushes;
    if (!(flushes > this.#checkedFlushes) || !this.#canApplySettings(session, state)) return;
    if (state.versionName !== '41.3.0') {
      this.#observeSettings = false;
      return;
    }
    this.#checkingSettings = true;
    void this.#applyRateSettings(session, blob, flushes).catch(error => {
      if (!this.#closed) this.options.onError(error);
    }).finally(() => { this.#checkingSettings = false; });
  }

  async #applyRateSettings(session, blob, flushes) {
    if (usesHardwareDecoder(await this.#initialSettings)) {
      this.#observeSettings = false;
      return;
    }
    if (this.#closed) return;
    const saved = await readDouyinRateSettings().catch(() => null);
    const state = session.stats();
    if (this.#closed || !this.#canApplySettings(session, state)) return;
    this.#checkedFlushes = flushes;
    if (!usesHardwareDecoder(saved)) return;

    // Reopen during startup so Douyin reads the server settings before either
    // player is created. Once the user interacts with content, the next launch
    // can apply the saved settings without interrupting the current activity.
    this.#observeSettings = false;
    await session.close();
    if (!this.#closed) await this.#open(blob, false);
  }

  stats() { return this.#session?.stats(); }
  labels() { return this.#session?.labels() ?? []; }
  pixels() { return this.#session?.pixels() ?? null; }
  sendBack() { return this.#session?.sendBack() ?? false; }
  holdFrame() { return this.#session?.holdFrame(); }

  close() {
    this.#closed = true;
    return this.#session?.close();
  }
}

async function apkStorageRoot() {
  try {
    return await navigator.storage.getDirectory();
  } catch (cause) {
    throw new Error('Browser file storage (OPFS) is unavailable for the APK.', { cause });
  }
}

async function openStagedApk(directory, name, blob, signal) {
  signal.throwIfAborted();
  const handle = await directory.getFileHandle(name, { create: true });
  if ((await handle.getFile()).size === blob.size) return handle;
  signal.throwIfAborted();
  let writable;
  const abort = () => { void writable.abort(signal.reason).catch(() => {}); };
  try {
    writable = await handle.createWritable();
    signal.throwIfAborted();
    signal.addEventListener('abort', abort, { once: true });
    // createWritable commits the replacement on close, including on browsers without move().
    await writable.write(blob);
    signal.throwIfAborted();
    await writable.close();
  } catch (error) {
    await writable?.abort(error).catch(() => {});
    throw error;
  } finally {
    signal.removeEventListener('abort', abort);
  }
  if ((await handle.getFile()).size !== blob.size) throw new Error('Incomplete staged APK');
  return handle;
}

const apkLockName = name => `${apkStagingDirectory}/file/${name}`;

async function holdStagedApk(locks, name, signal) {
  const acquired = Promise.withResolvers();
  const lease = Promise.withResolvers();
  const held = locks.request(apkLockName(name), { mode: 'shared', signal }, () => {
    acquired.resolve();
    return lease.promise;
  });
  void held.catch(acquired.reject);
  await acquired.promise;
  return () => {
    lease.resolve();
    return held;
  };
}

async function evictStagedApks(directory, prefix, name, locks) {
  for await (const [entry, handle] of directory.entries()) {
    if (entry === name || handle.kind !== 'file' || !entry.startsWith(prefix) ||
        !/^[0-9a-f]{64}\.apk$/.test(entry.slice(prefix.length))) continue;
    await locks.request(apkLockName(entry), { ifAvailable: true }, async lock => {
      if (lock) await directory.removeEntry(entry).catch(() => {});
    });
  }
}

export async function stageApk(packageName, blob, signal) {
  signal.throwIfAborted();
  const [root, apkKey] = await Promise.all([apkStorageRoot(), deriveApkKey(packageName, blob)]);
  signal.throwIfAborted();
  const directory = await root.getDirectoryHandle(apkStagingDirectory, { create: true });
  const prefix = `${encodeURIComponent(packageName)}-`;
  const name = `${prefix}${apkKey}.apk`;
  const locks = navigator.locks;
  if (!locks) {
    // Without a cross-tab lease, a handle may still be on its way to a reader.
    const handle = await openStagedApk(directory, name, blob, signal);
    signal.throwIfAborted();
    return { handle, apkKey, remove() {} };
  }

  const staged = Promise.withResolvers();
  void locks.request(`${apkStagingDirectory}/package/${prefix}`, { signal }, async () => {
    let handle;
    try {
      handle = await openStagedApk(directory, name, blob, signal);
    } catch (error) {
      if (error.name !== 'QuotaExceededError') throw error;
      await evictStagedApks(directory, prefix, name, locks);
      handle = await openStagedApk(directory, name, blob, signal);
    }
    // Keep the file pinned until the worker closes, including before it opens its OPFS handle.
    const release = await holdStagedApk(locks, name, signal);
    staged.resolve({ handle, apkKey, remove: release });
    await evictStagedApks(directory, prefix, name, locks);
  }).catch(staged.reject);
  return staged.promise;
}

export class ForegroundWorkerApk {
  #abort = new AbortController();
  #staging;
  #worker;
  #compositor;
  #networkSignals;
  #observer;
  #host;
  #input;
  #audio;
  #output;
  #size;
  #back;
  #backPending = false;
  #state;
  #labels = [];
  #tap;
  #ready = false;
  #closeWorkers;
  #shutdown;

  constructor(options) { this.options = options; }

  async start(blob) {
    try {
      await this.#start(blob);
    } catch (error) {
      if (this.#abort.signal.aborted) return;
      await this.close().catch(this.options.onError);
      throw error;
    }
  }

  async #start(blob) {
    const { surface, assets, packages, launch, locale, backend, viewport, initialMemory } = this.options;
    const { signal } = this.#abort;
    if (signal.aborted) return;
    this.#staging = stageApk(launch.package, blob, signal);
    const { host, canvas } = createForegroundSurface(surface, launch);
    this.#host = host;
    const worker = this.#worker = new WorkerClient(workerUrl, `foreground-${launch.package}`);
    const onError = error => { if (!signal.aborted) this.options.onError(error); };
    const compositor = this.#compositor = new CompositorClient(canvas, {
      name: `compositor-${launch.package}`, onError,
      onFrame: frame => {
        if (signal.aborted) {
          for (const { image } of frame.overlays ?? []) image.close();
        } else this.#receiveFrame(frame, canvas);
      },
    });
    worker.worker.addEventListener('message', ({ data }) => {
      try { this.#receiveState(data, canvas); }
      catch (error) { onError(error); }
    }, { signal });
    worker.worker.addEventListener('error', event => {
      if (this.#ready) this.options.onError(new Error(event.message));
    }, { signal });
    const { frameworkDex, fallbackDex, resources } = assets;
    const catalog = [...(packages ?? [])].filter(([name]) => name !== launch.apkName);
    const { port1, port2 } = new MessageChannel();
    const { port1: hostPort, port2: workerPort } = new MessageChannel();
    this.#closeWorkers = hostWorkers(hostPort);
    const signals = new Int32Array(new SharedArrayBuffer(8));
    let opened;
    try {
      // GPU setup, Wasm compilation and OPFS staging can all run before guest boot.
      const foreground = Promise.all([this.#staging, worker.request('prepare', { initialMemory, workerPort }, [workerPort])])
        .then(async ([{ handle, apkKey }]) => {
          const size = await waitForForegroundViewport(surface, viewport, signal);
          if (signal.aborted) return;
          return worker.request('open', {
            stagedName: handle.name, apkKey, size, assets: { frameworkDex, fallbackDex, resources },
            packages: catalog, launch, locale, fonts: port1, signals,
          }, [port1]);
        });
      [opened] = await Promise.all([foreground, compositor.prepare(backend, port2)]);
      if (signal.aborted) return;
      await compositor.open({ scene: opened.compositorScene, size: opened.display, signals });
    } finally {
      workerPort.close();
      port1.close();
      port2.close();
    }
    if (signal.aborted) return;
    this.#size = opened.display;
    this.#state = { orientation: opened.orientation, startupPending: opened.startupPending };
    // The compositor can show a welcome frame while native startup is still in progress.
    canvas.inert = Boolean(opened.startupPending);
    centerForegroundSurface(host, viewport(), this.#size);
    const { compositorScene: { memory, input }, networkSignals, audioRing, webviewRequests, webviewEvents } = opened;
    this.#networkSignals = networkSignals;
    const audio = this.#audio = new PcmAudioOutput({ wasmMemory: { buffer: memory } }, audioRing);
    const document = surface.ownerDocument;
    // The replacement guest can use the gesture that accepted Douyin's consent prompt.
    if (launch.package === douyinPackageName && document.defaultView?.navigator?.userActivation?.hasBeenActive) {
      audio.unlock();
    }
    for (const event of ['pointerdown', 'pointerup', 'keydown']) {
      host.addEventListener(event, () => audio.unlock(), { capture: true, signal });
    }
    const { onContentPointerDown } = this.options;
    if (onContentPointerDown) {
      canvas.addEventListener('pointerdown', () => {
        if (this.#ready && !this.#state.inputModal) onContentPointerDown();
      }, { signal });
    }
    const shared = new Memory({ HEAPU8: new Uint8Array(memory) });
    const writer = new AndroidInputWriter(shared, input, { wakeOnWrite: true });
    const webview = new BrowserIframeWebViewProvider(shared, webviewRequests, webviewEvents, host, {
      readFile: (id, url) => worker.request('readWebViewFile', { id, url }),
    });
    this.#output = new CompositorOutput(canvas, host, webview);
    // The guest clock starts after boot. Rebase DOM input to the same clock as worker ticks.
    const startedAt = performance.now();
    const guestTime = time => Math.max(0, time - startedAt);
    // Back must be ordered with pointer and IME events already in the ring.
    this.#back = () => writer.pressKey(4, guestTime(performance.now()));
    this.#input = attachAndroidInput(canvas, {
      write: (kind, action, time, ...args) => writer.write(kind, action, guestTime(time), ...args),
      ime: (action, text, time) => writer.ime(action, text, guestTime(time)),
    }, {
      // Use the guest size of the displayed frame while a resize is in flight.
      viewport: () => this.#size,
      onPointerUp: (x, y, distance) => {
        this.#tap = distance <= 12 ? { x, y, end: writer.ring.writeIndex } : undefined;
      },
    });
    this.#input.editor.setAttribute('aria-label', 'Android text input');
    this.#observer = new ResizeObserver(() => {
      const available = viewport();
      if (!available.width || !available.height) return;
      centerForegroundSurface(host, available, this.#size);
      void worker.request('resize', { size: available }).catch(onError);
      void compositor.resize(foregroundViewport(available, this.#state?.orientation)).catch(onError);
    });
    this.#observer.observe(surface);
    await Promise.all([compositor.start(), worker.request('start', { timeOrigin: performance.timeOrigin + startedAt })]);
    if (signal.aborted) return;
    const flushAppData = () => {
      void worker.request('flushAppData').catch(error => {
        if (!signal.aborted) this.options.onError(error);
      });
    };
    document.addEventListener('visibilitychange', () => {
      if (document.hidden) flushAppData();
    }, { signal });
    document.defaultView.addEventListener('pagehide', flushAppData, { signal });
  }

  #receiveState({ type, state, snapshot, message }, canvas) {
    if (type === 'error') this.options.onError(new Error(message));
    if (type !== 'state') return;
    const orientation = this.#state?.orientation;
    this.#state = { ...this.#state, ...snapshot, ...state };
    if (state.orientation !== orientation) {
      const available = this.options.viewport();
      if (available.width && available.height) {
        const size = foregroundViewport(available, state.orientation);
        void this.#compositor.resize(size).catch(error => {
          if (!this.#abort.signal.aborted) this.options.onError(error);
        });
      }
    }
    this.#syncInput(canvas);
  }

  #receiveFrame(frame, canvas) {
    const { stats, labels, size, inputModal } = frame;
    if (size.width !== this.#size.width || size.height !== this.#size.height)
      centerForegroundSurface(this.#host, this.options.viewport(), size);
    this.#size = size;
    this.#output.present(frame);
    const { frames: compositorSamples, ...presentation } = stats;
    this.#state = { ...this.#state, ...presentation, compositorSamples, inputModal,
      surfaceWidth: size.width, surfaceHeight: size.height };
    if (labels) this.#labels = labels;
    this.#syncInput(canvas);
  }

  #syncInput(canvas) {
    const state = this.#state;
    if (state.finishing) return this.options.onFinish();
    if (!state.presentedFrames || !state.package || state.startupPending) return;
    if (this.#backPending) this.#backPending = !this.#back();
    const active = canvas.ownerDocument.activeElement;
    if (!state.imeFocused && active === this.#input.editor) canvas.focus({ preventScroll: true });
    if (active !== canvas && active !== this.#input.editor) {
      this.#tap = undefined;
    } else if (this.#tap && state.imeFocused && ((state.inputEventsProcessed - this.#tap.end) | 0) >= 0) {
      // Android can post the focus change after the tick that consumes the tap.
      this.#input.focusIME(this.#tap.x, this.#tap.y);
      this.#tap = undefined;
    }
    if (!this.#ready) {
      this.#ready = true;
      canvas.inert = false;
      this.options.onReady();
      canvas.focus({ preventScroll: true });
    }
    if (!this.#abort.signal.aborted) this.options.onState?.(state);
  }

  stats() { return this.#audio ? { ...this.#state, ...this.#audio.stats() } : this.#state; }
  labels() { return this.#labels; }
  pixels() { return this.#ready ? this.#compositor.pixels() : null; }
  sendBack() {
    if (!this.#ready || this.#abort.signal.aborted) return false;
    this.#backPending = !this.#back();
    return true;
  }
  holdFrame() { return Promise.all([this.#worker?.request('hold'), this.#compositor?.stop()]); }

  close() {
    if (this.#abort.signal.aborted) return this.#shutdown;
    this.#abort.abort();
    this.#observer?.disconnect();
    this.#input?.dispose();
    this.#audio?.dispose();
    this.#output?.dispose();
    this.#input = this.#audio = this.#output = this.#back = undefined;
    this.#state = undefined;
    this.#labels = [];
    this.#host?.remove();
    this.#shutdown = this.#dispose();
    return this.#shutdown;
  }

  async #dispose() {
    const worker = this.#worker;
    const closeTransport = () => {
      if (this.#networkSignals) closeNetworkTransport(this.#networkSignals);
    };
    let transportTimer, shutdownTimer;
    let appDataSaved = false;
    let shutdownPhase = 'saving foreground app data';
    const shutdown = async () => {
      // A synchronous socket wait can delay the worker's first shutdown reply.
      transportTimer = setTimeout(closeTransport, 10_000);
      if (this.#ready) {
        try { appDataSaved = await worker.request('prepareShutdown') === true; }
        catch { /* Shutdown still attempts the final app-data save. */ }
      }
      // Give pending I/O a chance to finish after the app-data snapshot.
      clearTimeout(transportTimer);
      transportTimer = setTimeout(closeTransport, 3000);
      shutdownPhase = 'draining foreground work';
      await worker.request('drain');
      // The suspended guest call can still need the decoder until it drains.
      // Release shared-heap reads before destroying the scene.
      shutdownPhase = 'releasing the foreground compositor';
      await this.#compositor?.close().catch(error => this.options.onError(error));
      // Keep the foreground and its helpers alive through the final cache commits.
      clearTimeout(shutdownTimer);
      await worker.request('shutdown');
      return 'graceful';
    };
    try {
      if (worker) return await Promise.race([shutdown(), new Promise((resolve, reject) => {
        shutdownTimer = setTimeout(() => {
          // A stuck native call can outlive network cancellation. Once the
          // app-data snapshot is committed, terminate the isolated process.
          if (appDataSaved && shutdownPhase === 'draining foreground work') resolve('terminated');
          else reject(new Error(`Timed out ${shutdownPhase}`));
        }, 20_000);
      })]);
    } finally {
      clearTimeout(transportTimer);
      clearTimeout(shutdownTimer);
      closeTransport();
      this.#closeWorkers?.();
      worker?.close();
      this.#compositor?.terminate();
      const staged = await this.#staging?.catch(() => null);
      await staged?.remove();
    }
  }
}
