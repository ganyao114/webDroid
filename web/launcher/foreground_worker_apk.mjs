import { Memory } from '../surfaceflinger/abi.mjs';
import { PcmAudioOutput } from '../surfaceflinger/mediacodec_bridge.mjs';
import { AndroidInputWriter, attachAndroidInput } from '../surfaceflinger/input_ime.mjs';
import { BrowserIframeWebViewProvider } from '../surfaceflinger/webview_iframe.mjs';
import { WorkerClient } from '../workers/worker_rpc.mjs';
import { centerForegroundSurface, createForegroundSurface } from './foreground_java_apk.mjs';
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
  try {
    await blob.stream().pipeTo(await handle.createWritable(), { signal });
    return { handle, remove };
  } catch (error) {
    await remove();
    throw error;
  }
}

export class ForegroundWorkerApk {
  #abort = new AbortController();
  #staging;
  #worker;
  #networkSignals;
  #observer;
  #host;
  #input;
  #audio;
  #webview;
  #overlays = new Map();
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
    const { surface, assets, packages, launch, locale, backend, viewport, initialMemory } = this.options;
    const { signal } = this.#abort;
    this.#staging = stageApk(blob, signal);
    const { handle } = await this.#staging;
    if (signal.aborted) return;
    const { host, canvas } = createForegroundSurface(surface, launch);
    this.#host = host;
    const offscreen = canvas.transferControlToOffscreen();
    const worker = this.#worker = new WorkerClient(workerUrl, `foreground-${launch.package}`);
    worker.worker.addEventListener('message', ({ data }) => {
      try { this.#receive(data, canvas); }
      catch (error) { this.options.onError(error); }
    }, { signal });
    worker.worker.addEventListener('error', event => {
      if (this.#ready) this.options.onError(new Error(event.message));
    }, { signal });
    const { frameworkDex, fallbackDex, resources } = assets;
    const catalog = [...(packages ?? [])].filter(([name]) => name !== launch.apkName);
    this.#size = viewport();
    const { memory, networkSignals, input, audioRing, webviewRequests, webviewEvents } = await worker.request('open', {
      handle, canvas: offscreen, size: this.#size, assets: { frameworkDex, fallbackDex, resources },
      packages: catalog, launch, locale, backend, initialMemory,
    }, [offscreen]);
    if (signal.aborted) return;
    this.#networkSignals = networkSignals;
    const audio = this.#audio = new PcmAudioOutput({ wasmMemory: { buffer: memory } }, audioRing);
    for (const event of ['pointerdown', 'pointerup', 'keydown']) {
      host.addEventListener(event, () => audio.unlock(), { capture: true, signal });
    }
    const shared = new Memory({ HEAPU8: new Uint8Array(memory) });
    const writer = new AndroidInputWriter(shared, input, { wakeOnWrite: true });
    this.#webview = new BrowserIframeWebViewProvider(shared, webviewRequests, webviewEvents, host, {
      readFile: (id, url) => worker.request('readWebViewFile', { id, url }),
    });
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
      void worker.request('resize', { size: available }).catch(error => {
        if (!signal.aborted) this.options.onError(error);
      });
    });
    this.#observer.observe(surface);
    await worker.request('start', { timeOrigin: performance.timeOrigin + startedAt });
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

  #receive({ type, state, snapshot, labels, size, inputRead, layout, inputModal, overlays, message }, canvas) {
    if (type === 'error') this.options.onError(new Error(message));
    if (type !== 'frame') return;
    this.#state = { ...this.#state, ...snapshot, ...state, inputModal, surfaceWidth: size.width, surfaceHeight: size.height };
    if (labels) this.#labels = labels;
    if (size.width !== this.#size.width || size.height !== this.#size.height)
      centerForegroundSurface(this.#host, this.options.viewport(), size);
    this.#size = size;
    if (state.finishing) {
      for (const { image } of overlays ?? []) image.close();
      this.options.onFinish();
      return;
    }
    if (this.#backPending) this.#backPending = !this.#back();
    this.#webview.pump();
    if (layout.length) {
      const rect = canvas.getBoundingClientRect();
      const sx = rect.width / size.width, sy = rect.height / size.height;
      for (const [id, layer, order, alpha, width, height, matrix, clipPath] of layout) {
        const [a, b, c, d, x, y] = matrix;
        this.#webview.layout(id, layer, order, alpha, width, height,
          [sx * a, sy * b, sx * c, sy * d, sx * x, sy * y], clipPath);
      }
    }
    this.#webview.finishLayout(inputModal);
    if (overlays) this.#presentOverlays(canvas, overlays);
    const active = canvas.ownerDocument.activeElement;
    if (!state.imeFocused && active === this.#input.editor) canvas.focus({ preventScroll: true });
    if (active !== canvas && active !== this.#input.editor) {
      this.#tap = undefined;
    } else if (this.#tap && state.imeFocused && ((inputRead - this.#tap.end) | 0) >= 0) {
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

  #presentOverlays(canvas, overlays) {
    if (!overlays.length && !this.#overlays.size) return;
    const active = new Set();
    for (const { plane, order, image } of overlays) {
      active.add(plane);
      let output = this.#overlays.get(plane);
      if (!output) {
        output = canvas.ownerDocument.createElement('canvas');
        Object.assign(output.style, {
          position: 'absolute', inset: '0', width: '100%', height: '100%', objectFit: 'fill', pointerEvents: 'none',
        });
        this.#host.append(output);
        this.#overlays.set(plane, output);
      }
      output.style.zIndex = String(order);
      if (output.width !== image.width) output.width = image.width;
      if (output.height !== image.height) output.height = image.height;
      output.getContext('bitmaprenderer').transferFromImageBitmap(image);
    }
    for (const [plane, output] of this.#overlays) {
      if (active.has(plane)) continue;
      output.remove();
      this.#overlays.delete(plane);
    }
    canvas.style.opacity = active.has(0) ? '0' : '';
  }

  stats() { return this.#audio ? { ...this.#state, ...this.#audio.stats() } : this.#state; }
  labels() { return this.#labels; }
  pixels() { return this.#ready ? this.#worker.request('pixels') : null; }
  sendBack() {
    if (!this.#ready || this.#abort.signal.aborted) return false;
    this.#backPending = !this.#back();
    return true;
  }
  holdFrame() { return this.#worker?.request('hold'); }

  close() {
    if (this.#abort.signal.aborted) return this.#shutdown;
    this.#abort.abort();
    this.#observer?.disconnect();
    this.#input?.dispose();
    this.#audio?.dispose();
    this.#webview?.dispose();
    this.#input = this.#audio = this.#webview = this.#back = undefined;
    this.#state = undefined;
    this.#labels = [];
    this.#overlays.clear();
    this.#host?.remove();
    this.#shutdown = this.#dispose();
    return this.#shutdown;
  }

  async #dispose() {
    const worker = this.#worker;
    const closeTransport = () => {
      if (this.#networkSignals) closeNetworkTransport(this.#networkSignals);
    };
    let transportTimer;
    try {
      if (worker && this.#ready) {
        try { await worker.request('prepareShutdown'); }
        catch { /* Shutdown still attempts the final app-data save. */ }
      }
      if (worker) {
        // Give pending I/O a chance to finish after the app-data snapshot.
        // Closing the transport wakes socket calls that still hold the guest stack.
        transportTimer = setTimeout(closeTransport, 3000);
        await worker.request('shutdown');
      }
    } finally {
      clearTimeout(transportTimer);
      closeTransport();
      worker?.close();
      const staged = await this.#staging?.catch(() => null);
      await staged?.remove();
    }
  }
}
