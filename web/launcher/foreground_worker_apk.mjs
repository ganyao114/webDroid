import { Memory } from '../surfaceflinger/abi.mjs';
import { CompositorClient, CompositorOutput } from '../surfaceflinger/compositor_client.mjs';
import { PcmAudioOutput } from '../surfaceflinger/mediacodec_bridge.mjs';
import { AndroidInputWriter, attachAndroidInput } from '../surfaceflinger/input_ime.mjs';
import { BrowserIframeWebViewProvider } from '../surfaceflinger/webview_iframe.mjs';
import { WorkerClient } from '../workers/worker_rpc.mjs';
import { centerForegroundSurface, createForegroundSurface, foregroundViewport } from './foreground_java_apk.mjs';
import { closeNetworkTransport } from './net_bridge_protocol.mjs';

const workerUrl = new URL('./foreground_worker.mjs', import.meta.url);

async function stageApk(blob, signal) {
  const directory = await navigator.storage.getDirectory();
  signal.throwIfAborted();
  const name = `wa-foreground-${crypto.randomUUID()}.apk`;
  const handle = await directory.getFileHandle(name, { create: true });
  const remove = async () => {
    // A terminated worker's OPFS lock can outlive Worker.terminate().
    const deadline = performance.now() + 3000;
    for (;;) {
      try {
        await directory.removeEntry(name);
        return;
      } catch (error) {
        if (error.name === 'NotFoundError') return;
        if (error.name !== 'NoModificationAllowedError' || performance.now() >= deadline) throw error;
        await new Promise(resolve => setTimeout(resolve, 50));
      }
    }
  };
  let writable;
  const abort = () => { void writable.abort(signal.reason).catch(() => {}); };
  try {
    writable = await handle.createWritable();
    signal.throwIfAborted();
    signal.addEventListener('abort', abort, { once: true });
    // Let OPFS write the Blob directly instead of copying each chunk through JavaScript.
    await writable.write(blob);
    signal.throwIfAborted();
    await writable.close();
    return { handle, remove };
  } catch (error) {
    await writable?.abort(error).catch(() => {});
    await remove();
    throw error;
  } finally {
    signal.removeEventListener('abort', abort);
  }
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
    this.#staging = stageApk(blob, signal);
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
    this.#size = viewport();
    const { port1, port2 } = new MessageChannel();
    const signals = new Int32Array(new SharedArrayBuffer(8));
    let opened;
    try {
      // GPU setup, Wasm compilation and OPFS staging can all run before guest boot.
      const foreground = Promise.all([this.#staging, worker.request('prepare', { initialMemory })]).then(([{ handle }]) => {
        if (signal.aborted) return;
        return worker.request('open', {
          handle, size: this.#size, assets: { frameworkDex, fallbackDex, resources },
          packages: catalog, launch, locale, fonts: port1, signals,
        }, [port1]);
      });
      [opened] = await Promise.all([foreground, compositor.prepare(backend, port2)]);
      if (signal.aborted) return;
      await compositor.open({ scene: opened.compositorScene, size: opened.display, signals });
    } finally {
      port1.close();
      port2.close();
    }
    if (signal.aborted) return;
    this.#size = opened.display;
    this.#state = { orientation: opened.orientation };
    centerForegroundSurface(host, viewport(), this.#size);
    const { compositorScene: { memory, input }, networkSignals, audioRing, webviewRequests, webviewEvents } = opened;
    this.#networkSignals = networkSignals;
    const audio = this.#audio = new PcmAudioOutput({ wasmMemory: { buffer: memory } }, audioRing);
    for (const event of ['pointerdown', 'pointerup', 'keydown']) {
      host.addEventListener(event, () => audio.unlock(), { capture: true, signal });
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
      centerForegroundSurface(host, available, this.#size);
      void worker.request('resize', { size: available }).catch(onError);
      void compositor.resize(foregroundViewport(available, this.#state?.orientation)).catch(onError);
    });
    this.#observer.observe(surface);
    await Promise.all([compositor.start(), worker.request('start', { timeOrigin: performance.timeOrigin + startedAt })]);
    if (signal.aborted) return;
    const document = surface.ownerDocument;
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
      const size = foregroundViewport(this.options.viewport(), state.orientation);
      void this.#compositor.resize(size).catch(error => {
        if (!this.#abort.signal.aborted) this.options.onError(error);
      });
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
    if (!state.presentedFrames || !state.package) return;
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
      this.options.onReady();
      canvas.focus({ preventScroll: true });
    }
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
      shutdownPhase = 'closing the foreground app';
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
      worker?.close();
      this.#compositor?.terminate();
      const staged = await this.#staging?.catch(() => null);
      await staged?.remove();
    }
  }
}
