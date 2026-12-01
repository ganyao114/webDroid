import { Action, Input, Memory } from '../surfaceflinger/abi.mjs';
import { loadAospRoboto, shareSurfaceFonts } from '../surfaceflinger/atlas_cache.mjs';
import { createSurfaceFlingerCompositor } from '../surfaceflinger/compositor.mjs';
import { CompositorClient, CompositorOutput } from '../surfaceflinger/compositor_client.mjs';
import { AndroidInputWriter, attachAndroidInput } from '../surfaceflinger/input_ime.mjs';
import { shareSurfaceFlingerScene } from '../surfaceflinger/shared_scene.mjs';
import { BrowserIframeWebViewProvider } from '../surfaceflinger/webview_iframe.mjs';
import { largeApkThreshold, LauncherAbi } from './abi_helpers.mjs';
import { launcherName, loadAndroidSystem, loadLauncherAssets, systemUiName } from './assets.mjs';
import { ForegroundApk, LauncherAudio } from './foreground_apk.mjs';
import { sceneLabels } from './scene_labels.mjs';

const frameInterval = 1000 / 60;
const historySize = 600;
const androidHome = 3;
const androidBack = 4;
const androidRecents = 187;
const moveHome = 122;

function mean(samples) {
  return samples.length ? samples.reduce((sum, sample) => sum + sample, 0) / samples.length : 0;
}

function p95(samples) {
  samples.sort((a, b) => a - b);
  return samples[Math.ceil(samples.length * 0.95) - 1] ?? 0;
}

export class LauncherHost {
  #apks = new Map();
  #audio = new LauncherAudio();
  #abort = new AbortController();
  #module;
  #assets;
  #session;
  #active;
  #retiring = new Map();
  #initialization;
  #shutdown;
  #phase = 'starting';
  #raf;
  #nextFrame;
  #lastFrame;
  #started;
  #history = new Array(historySize);
  #frames = 0;

  constructor({ canvas, appSurface, surfaceHost, viewport, backend = 'auto', locale = 'en-US',
    gesturalNavigation = false, loadSystem = loadAndroidSystem, loadAssets = loadLauncherAssets,
    onChange, onRecents, onError }) {
    if (!['auto', 'webgpu', 'webgl2'].includes(backend)) throw new Error(`Invalid GPU backend ${backend}`);
    this.canvas = canvas;
    this.appSurface = appSurface;
    this.surfaceHost = surfaceHost;
    this.viewport = viewport;
    this.backend = backend;
    this.locale = locale;
    this.gesturalNavigation = gesturalNavigation;
    this.loadSystem = loadSystem;
    this.loadAssets = loadAssets;
    this.onChange = onChange;
    this.onRecents = onRecents;
    this.onError = onError;
    canvas.ownerDocument.addEventListener('keydown', event => {
      if (!this.#active || (event.defaultPrevented && event.key !== 'Home') || event.isComposing ||
          !['Home', 'Escape', 'BrowserBack'].includes(event.key)) return;
      event.preventDefault();
      this.navigate(event.key === 'Home' ? 'home' : 'back');
    }, { signal: this.#abort.signal });
  }

  get phase() { return this.#phase; }
  get launcherSources() { return this.#assets?.launcherSources; }
  get frames() { return this.#frames; }
  get editor() { return this.#session?.input?.editor; }
  get activeLaunch() { return this.#active?.launch; }
  get app() { return this.#active?.foreground.stats() ?? null; }

  start() {
    if (this.#abort.signal.aborted) return Promise.reject(new Error('Launcher3 is closed'));
    this.#initialization ??= this.#start();
    return this.#initialization;
  }

  async #start() {
    this.#started = performance.now();
    try {
      if (!globalThis.crossOriginIsolated) throw new Error('Launcher3 requires COOP and COEP for shared Wasm memory');
      [this.#module, this.#assets] = await Promise.all([
        this.loadSystem(), this.loadAssets({ signal: this.#abort.signal }),
        loadAospRoboto(this.canvas.ownerDocument),
      ]);
      if (this.#abort.signal.aborted) return;
      for (const { name, bytes } of this.#assets.apks) this.#apks.set(name, bytes);
      await this.#boot();
    } catch (error) {
      if (this.#abort.signal.aborted) return;
      this.#fail(error);
      throw error;
    }
  }

  size() {
    const supplied = this.viewport?.();
    return {
      width: Math.max(1, Math.round(supplied?.width || this.canvas.clientWidth || this.canvas.width)),
      height: Math.max(1, Math.round(supplied?.height || this.canvas.clientHeight || this.canvas.height)),
      densityDpi: supplied?.densityDpi ?? 160,
      pixelRatio: supplied?.pixelRatio ?? this.canvas.ownerDocument.defaultView.devicePixelRatio ?? 1,
    };
  }

  async #boot() {
    const abi = new LauncherAbi(this.#module);
    const session = this.#session = { abi, size: this.size() };
    try {
      abi.create(session.size, this.locale);
      // Stage the largest APK buffer before DEX loading fragments the Wasm heap.
      abi.setFrameworkResources(this.#assets.resources);
      abi.loadFrameworkDex(this.#assets.frameworkDex);
      abi.loadFallbackDex(this.#assets.fallbackDex);
      for (const [name, source] of this.#apks) abi.installApk(name, source);
      abi.loadSystemUiApk(systemUiName, this.#assets.systemUi);
      abi.bootApk(launcherName, this.#assets.launcher);
      if (this.gesturalNavigation) abi.setGestureNavigation(true);
      session.scene = abi.scene;
      if (this.#module._wa_sf_browser_scene && this.canvas.transferControlToOffscreen &&
          this.#module.wasmMemory?.buffer instanceof SharedArrayBuffer) await this.#openCompositorWorker(session);
      else await this.#openLocalCompositor(session);
      if (this.#abort.signal.aborted) {
        await this.#disposeSession();
        return;
      }
      this.#bindInput(session);
      session.ready = true;
      this.#setPhase('launcher');
      this.#startLoop();
    } catch (error) {
      await this.#disposeSession();
      throw error;
    }
  }

  async #openCompositorWorker(session) {
    const module = this.#module;
    const scene = shareSurfaceFlingerScene(module, session.scene);
    const memory = new Memory(module);
    session.inputWriter = new AndroidInputWriter(memory, scene.input);
    const host = this.surfaceHost ?? this.canvas.parentElement;
    const webview = this.surfaceHost && new BrowserIframeWebViewProvider(memory,
      module._wa_sf_webview_requests(session.scene), module._wa_sf_webview_events(session.scene), host);
    session.output = new CompositorOutput(this.canvas, host, webview);
    const { port1, port2 } = new MessageChannel();
    session.releaseFonts = shareSurfaceFonts(port1);
    session.compositor = session.compositorWorker = new CompositorClient(this.canvas, {
      name: 'compositor-launcher3', onError: error => this.#fail(error),
      onFrame: frame => this.#present(session, frame),
    });
    try {
      await session.compositorWorker.prepare(this.backend, port2);
      session.graphics = await session.compositorWorker.open({ scene, size: session.size, reportEveryFrame: true });
    } finally {
      port2.close();
    }
  }

  async #openLocalCompositor(session) {
    // Embedders can supply launcher modules with the original in-thread ABI.
    const compositor = session.compositor = await createSurfaceFlingerCompositor({
      module: this.#module, scene: session.scene, canvas: this.canvas, webviewHost: this.surfaceHost,
      preferredBackend: this.backend, viewport: () => this.size(),
      onVsync: () => {
        const { width, height, dpi: densityDpi } = compositor;
        this.#resizeGuest(session, { width, height, densityDpi });
        session.committed = this.#tickGuest(session, session.tickTime);
      },
      onError: error => this.#fail(error),
      onCanvasChanged: canvas => {
        this.canvas = canvas;
        if (session.ready && !this.#abort.signal.aborted) this.#bindInput(session);
      },
    });
    this.canvas = compositor.canvas;
    session.inputWriter = compositor.input;
    session.graphics = compositor.stats(compositor.frame);
  }

  #bindInput(session) {
    session.input?.dispose();
    session.canvasEvents?.abort();
    session.canvasEvents = new AbortController();
    const input = session.inputWriter;
    const active = () => this.#phase === 'launcher';
    const writer = {
      write: (kind, action, time, pointer, key, meta, x, y, ...rest) => {
        if (this.#active && kind === Input.MOTION && action <= Action.CANCEL) {
          try {
            const nav = session.abi.touchNavigation(action, time, x, y);
            if (nav === androidHome) this.navigate('home');
            if (nav === androidBack) this.navigate('back');
            if (nav === androidRecents) this.navigate('recents');
            return true;
          } catch (error) {
            this.#fail(error);
            return false;
          }
        }
        if (!active()) return false;
        let code = key;
        if (kind === Input.KEY) {
          if (key === moveHome) code = androidHome;
          if (action === Action.UP && (code === androidBack || code === androidHome)) session.input.blurIME();
        }
        return input.write(kind, action, time, pointer, code, meta, x, y, ...rest);
      },
      ime: (...args) => active() && input.ime(...args),
    };
    session.input = attachAndroidInput(this.canvas, writer, {
      viewport: () => this.#active ? session.size : this.size(),
      onPointerUp: (x, y, distance) => {
        if (!active() || distance > 12) return;
        const search = this.state()?.searchBounds;
        if (search && x >= search.left && x < search.right && y >= search.top && y < search.bottom)
          session.input.focusIME(x, y);
        else session.input.blurIME();
      },
    });
    for (const name of ['pointerdown', 'keydown']) {
      this.canvas.addEventListener(name, event => {
        if (event.isTrusted && active()) this.unlockAudio();
      }, { signal: session.canvasEvents.signal });
    }
  }

  unlockAudio() {
    if (typeof AudioContext === 'function') void this.#audio.unlock().catch(() => {});
  }

  #setPhase(phase) {
    this.#phase = phase;
    this.onChange?.(this);
  }

  #startLoop() {
    if (this.#phase !== 'launcher' || this.#raf !== undefined) return;
    this.#nextFrame = undefined;
    this.#lastFrame = undefined;
    void this.#session.compositorWorker?.start().catch(error => this.#fail(error));
    this.#raf = requestAnimationFrame(this.#animate);
  }

  #stopLoop() {
    if (this.#raf !== undefined) cancelAnimationFrame(this.#raf);
    this.#raf = undefined;
    if (this.#session?.ready) void this.#session.compositorWorker?.stop().catch(error => this.#fail(error));
  }

  #animate = timestamp => {
    this.#raf = undefined;
    if (this.#phase !== 'launcher') return;
    try {
      this.#nextFrame ??= timestamp;
      if (timestamp + 1 >= this.#nextFrame) {
        this.#nextFrame += frameInterval;
        if (this.#nextFrame < timestamp - frameInterval) this.#nextFrame = timestamp + frameInterval;
        this.#tick(timestamp);
      }
      if (this.#phase === 'launcher') this.#raf = requestAnimationFrame(this.#animate);
    } catch (error) {
      this.#fail(error);
    }
  };

  #tick(timestamp) {
    const session = this.#session;
    if (session.compositorWorker) {
      this.#resizeGuest(session, this.size());
      if (!this.#tickGuest(session, timestamp)) return;
    } else {
      const { compositor } = session;
      session.tickTime = timestamp;
      if (!compositor.render(timestamp)) return;
      this.#recordFrame(session, timestamp, performance.now() - session.tickEnd, compositor.stats(compositor.frame));
      if (!session.committed) return;
    }
    const { abi } = session;
    if (abi.consumeRecents()) this.navigate('recents');
    const launch = abi.consumeLaunch();
    if (launch?.pending) void this.#launch(launch);
  }

  #resizeGuest(session, size) {
    if (Object.keys(size).every(key => size[key] === session.size[key])) return;
    session.size = size;
    session.abi.resize(size);
    void session.compositorWorker?.resize(size).catch(error => this.#fail(error));
  }

  #tickGuest(session, timestamp) {
    const start = performance.now();
    // A compositor may still have the scene slot borrowed. The transaction
    // remains pending and is retried by the next tick in that case.
    const committed = session.abi.tick(timestamp);
    session.tickEnd = performance.now();
    session.tickMs = session.tickEnd - start;
    return committed;
  }

  #present(session, frame) {
    if (frame.labels) session.labels = frame.labels;
    if (this.#phase !== 'launcher' || session !== this.#session) {
      for (const { image } of frame.overlays ?? []) image.close();
      return;
    }
    session.output.present(frame);
    this.#recordFrame(session, frame.presentedAt, frame.replayMs, frame.stats);
  }

  #recordFrame(session, timestamp, replayMs, stats) {
    session.graphics = stats;
    const frameMs = this.#lastFrame === undefined ? 0 : timestamp - this.#lastFrame;
    this.#lastFrame = timestamp;
    this.#history[this.#frames++ % historySize] = { frameMs, tickMs: session.tickMs ?? 0, replayMs };
    this.bootMs ??= performance.now() - this.#started;
  }

  stats(sinceFrame = this.#frames - 120) {
    const { compositor, compositorWorker, graphics } = this.#session ?? {};
    const gpu = compositorWorker ? graphics : compositor?.stats(compositor.frame);
    const frameMs = [], tickMs = [], replayMs = [];
    for (let n = Math.max(0, sinceFrame, this.#frames - historySize); n < this.#frames; ++n) {
      const sample = this.#history[n % historySize];
      if (sample.frameMs > 0) frameMs.push(sample.frameMs);
      tickMs.push(sample.tickMs);
      replayMs.push(sample.replayMs);
    }
    const interval = mean(frameMs);
    return {
      ...gpu, frames: tickMs.length, avg_fps: interval ? 1000 / interval : 0, p95_frame_ms: p95(frameMs),
      avg_wasm_tick_ms: mean(tickMs), p95_wasm_tick_ms: p95(tickMs), avg_gpu_replay_ms: mean(replayMs),
    };
  }

  pixels() { return this.#session.compositor.pixels(); }
  state() { return this.#session?.ready ? this.#session.abi.state() : null; }
  labels() {
    const session = this.#session;
    if (!session?.ready) return [];
    return session.compositorWorker ? session.labels ?? [] : sceneLabels(this.#module, session.scene);
  }
  appLabels() { return this.#active?.foreground.labels() ?? []; }
  appPixels() { return this.#active?.foreground.pixels() ?? null; }

  async installApkFile(file, filename = file.name) {
    const source = file.size > largeApkThreshold ? file : new Uint8Array(await file.arrayBuffer());
    this.#abort.signal.throwIfAborted();
    return this.installApk(filename, source);
  }

  installApk(filename, source) {
    if (!this.#session?.ready) throw new Error('Launcher3 is still starting');
    if (!/\.apk$/i.test(filename) || /[\\/\0]/.test(filename)) throw new TypeError('Choose an APK file');
    const isBlob = source instanceof Blob;
    const size = isBlob ? source.size : source?.byteLength;
    if (!(isBlob || source instanceof Uint8Array) || !size) {
      throw new TypeError('The APK is empty');
    }
    if (!isBlob && size > largeApkThreshold)
      throw new TypeError('Choose a File or Blob for an APK over 64 MiB');
    let name = filename;
    for (let n = 2; this.#apks.has(name); ++n) name = `${filename.slice(0, -4)}-${n}.apk`;
    const owned = isBlob ? source : new Uint8Array(source);
    this.#session.abi.installApk(name, owned);
    this.#apks.set(name, owned);
    return name;
  }

  openAllApps() {
    if (this.#phase !== 'launcher' || this.state()?.drawerOpen) return;
    try {
      this.#session.abi.openAllApps();
    } catch (error) {
      this.#fail(error);
    }
  }

  navigate(action) {
    if (!this.#session?.ready) return;
    const active = this.#active;
    try {
      if (action === 'recents') {
        if (this.#active) this.#returnHome();
        this.#session.input.blurIME();
        this.onRecents?.(this);
      } else if (active) {
        const handled = action === 'back' && active.foreground.sendBack();
        if (handled instanceof Promise) {
          void handled.then(result => {
            if (!result && active === this.#active) this.#returnHome();
          }).catch(error => this.#launchFailed(active, error));
        } else if (!handled) {
          this.#returnHome();
        }
      } else if (this.#phase === 'launcher') {
        this.#session.input.blurIME();
        if (action === 'back') this.#session.abi.back();
        else this.#session.abi.home();
      }
    } catch (error) {
      if (active === this.#active && active) this.#launchFailed(active, error);
      else this.#fail(error);
    }
  }

  reopenRecent() {
    if (this.recent && this.#phase === 'launcher') void this.#launch(this.recent);
  }

  launchInstalled(apkName, { package: pkg, activity = '', label = '' } = {}) {
    if (this.#phase !== 'launcher') return;
    if (!this.#apks.has(apkName)) throw new Error(`Unknown installed APK ${apkName}`);
    void this.#launch({ apkName, package: pkg, activity, label: label || pkg });
  }

  async #launch(launch) {
    const { abi, input } = this.#session;
    let active;
    try {
      const source = this.#apks.get(launch.apkName);
      if (!source) throw new Error(`The APK for ${launch.package} is unavailable (${launch.apkName})`);
      const { top, bottom } = abi.state().systemUiInsets;
      const height = this.#session.size.height;
      const contentFraction = (height - top - bottom) / height;
      this.appSurface.style.inset = `${100 * top / height}% 0 ${100 * bottom / height}%`;
      abi.pause();
      this.#stopLoop();
      input.blurIME();
      const foreground = new ForegroundApk({
        surface: this.appSurface, launch, audio: this.#audio,
        launcherModule: this.#module, loadSystem: this.loadSystem, assets: this.#assets,
        packages: this.#apks, locale: this.locale, backend: this.backend,
        viewport: () => {
          const size = this.size();
          return { ...size, height: Math.max(1, Math.round(size.height * contentFraction)) };
        },
        onReady: () => {
          if (active !== this.#active) return;
          this.recent = launch;
          this.#setPhase('app');
        },
        onError: error => this.#launchFailed(active, error),
        onFinish: () => { if (active === this.#active) this.#returnHome(); },
      });
      active = this.#active = { launch, foreground };
      this.#setPhase('opening-app');
      const previous = this.#retiring.get(launch.package);
      if (previous) await previous;
      if (active !== this.#active) return;
      await foreground.start(source);
    } catch (error) {
      if (!active || active === this.#active) this.#launchFailed(active, error);
    }
  }

  #launchFailed(active, error) {
    if (active) {
      if (active !== this.#active) return;
      this.navigate('home');
    }
    this.onError?.(error);
  }

  #closeForeground() {
    const active = this.#active;
    this.#active = undefined;
    if (!active) return;
    try {
      const shutdown = active.foreground.close();
      if (shutdown) {
        const pkg = active.launch.package;
        const closed = Promise.all([this.#retiring.get(pkg), shutdown.catch(error => this.onError?.(error))]);
        this.#retiring.set(pkg, closed);
        void closed.finally(() => {
          if (this.#retiring.get(pkg) === closed) this.#retiring.delete(pkg);
        });
      }
    } catch (error) {
      this.onError?.(error);
    }
  }

  #returnHome() {
    this.#closeForeground();
    this.#session.abi.resume();
    this.#session.abi.home();
    this.#setPhase('launcher');
    this.canvas.focus({ preventScroll: true });
    this.#startLoop();
  }

  // Hold the last submitted app frame while the CDP client captures the milestone.
  holdAppFrame() { return this.#active?.foreground.holdFrame(); }

  async setLocale(locale) {
    if (locale === this.locale || this.#phase !== 'launcher') return;
    this.locale = locale;
    this.#started = performance.now();
    this.bootMs = undefined;
    this.#frames = 0;
    this.#setPhase('starting');
    await this.#disposeSession();
    const nextCanvas = this.canvas.cloneNode(false);
    this.canvas.replaceWith(nextCanvas);
    this.canvas = nextCanvas;
    // A locale change restarts Android. Start with a fresh linear heap so a
    // previous session's large APK allocations cannot fragment the next boot.
    this.#module = undefined;
    this.#initialization = (async () => {
      this.#module = await this.loadSystem();
      if (!this.#abort.signal.aborted) await this.#boot();
    })();
    try {
      await this.#initialization;
    } catch (error) {
      if (this.#abort.signal.aborted) return;
      this.#fail(error);
      throw error;
    }
  }

  #fail(error) {
    if (this.#abort.signal.aborted || this.#phase === 'error') return;
    this.error = error;
    this.#stopLoop();
    this.#setPhase('error');
    this.onError?.(error);
  }

  async #disposeSession() {
    this.#stopLoop();
    const session = this.#session;
    this.#session = undefined;
    if (!session) return;
    session.input?.dispose();
    session.canvasEvents?.abort();
    session.releaseFonts?.();
    session.output?.dispose();
    try {
      if (session.compositorWorker) await session.compositorWorker.close();
      else session.compositor?.dispose();
    } finally {
      session.abi.dispose();
    }
  }

  close() {
    if (this.#shutdown) return this.#shutdown;
    this.#abort.abort();
    this.#setPhase('closed');
    this.#stopLoop();
    this.#closeForeground();
    // A compositor initializing on WebGPU may still need the native scene.
    this.#shutdown = Promise.resolve(this.#initialization).catch(() => {}).then(async () => {
      await this.#disposeSession();
      this.#apks.clear();
      this.#assets = this.#module = undefined;
      await Promise.all([...this.#retiring.values(), this.#audio.close()]);
    });
    return this.#shutdown;
  }
}
