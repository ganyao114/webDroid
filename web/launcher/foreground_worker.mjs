import { loadAospRoboto } from '../surfaceflinger/atlas_cache.mjs';
import { createSurfaceFlingerCompositor } from '../surfaceflinger/compositor.mjs';
import { serveWorker } from '../workers/worker_rpc.mjs';
import { measureApkReads } from './abi_helpers.mjs';
import { loadAndroidSystem } from './assets.mjs';
import { createBootCache } from './boot_cache.mjs';
import { bootForegroundActivity } from './foreground_java_apk.mjs';
import { createNetBridge } from './net_bridge.mjs';
import { BridgeState, Signal } from './net_bridge_protocol.mjs';
import { sceneLabels } from './scene_labels.mjs';

let abi, compositor, access, bootCache, netBridge, viewport, startedAt, workerTimer;
let workerMessage, workerMessageId = 0, pumping = false;
const workerPumpChannel = new MessageChannel();

function stopWorkerPump() {
  pumping = false;
  clearTimeout(workerTimer);
  workerTimer = undefined;
  workerMessage = undefined;
}

function pumpWorkers() {
  workerTimer = undefined;
  try {
    compositor.codec.pump();
    const delay = abi.pumpWorkers();
    compositor.codec.pump();
    scheduleWorkerPump(delay);
  } catch (error) {
    stopWorkerPump();
    compositor.stop();
    self.postMessage({ type: 'error', message: error?.stack ?? String(error) });
  }
}

workerPumpChannel.port1.onmessage = ({ data }) => {
  if (data !== workerMessage) return;
  workerMessage = undefined;
  pumpWorkers();
};

function scheduleWorkerPump(delay = 0) {
  if (!pumping || workerMessage !== undefined || delay === 0x7fffffff) return;
  if (delay <= 0) {
    clearTimeout(workerTimer);
    workerTimer = undefined;
    workerMessage = ++workerMessageId;
    workerPumpChannel.port2.postMessage(workerMessage);
  } else if (workerTimer === undefined) {
    workerTimer = setTimeout(pumpWorkers, delay);
  }
}

async function watchNetwork(bridge) {
  const { signals } = bridge;
  let observed = Atomics.load(signals, Signal.CLIENT);
  while (netBridge === bridge && Atomics.load(signals, Signal.STATE) !== BridgeState.CLOSED) {
    await Atomics.waitAsync(signals, Signal.CLIENT, observed).value;
    observed = Atomics.load(signals, Signal.CLIENT);
    // Network completions can arrive between timer checks and display frames.
    if (netBridge === bridge) scheduleWorkerPump();
  }
}

function dispose() {
  stopWorkerPump();
  bootCache?.close();
  bootCache = undefined;
  try {
    compositor?.dispose();
  } finally {
    try {
      abi?.dispose();
    } finally {
      netBridge?.close();
      access?.close();
      compositor = abi = access = netBridge = undefined;
    }
  }
}

serveWorker({
  async open({ handle, canvas, size, assets, packages, launch, locale, backend }) {
    let failed = false;
    try {
      const apk = handle.createSyncAccessHandle({ mode: 'read-only' }).then(opened => {
        if (failed) {
          opened.close();
          return;
        }
        access = opened;
        return { size: opened.getSize(), read: (target, offset) => opened.read(target, { at: offset }) };
      });
      // Wait briefly for cache preloading in parallel with instantiation so warm
      // launches hydrate before synchronous boot blocks the worker event loop.
      const cache = bootCache = createBootCache(launch.package, apk, { dex: true, appData: true });
      netBridge = createNetBridge();
      const cacheBudget = new Promise(resolve => setTimeout(resolve, 250));
      const [module, , { size: apkSize, read }] = await Promise.all([
        loadAndroidSystem({
          largeApk: true,
          // Guest libraries use stderr for diagnostics and startup messages.
          // ABI failures propagate as worker errors with the foreground status.
          printErr: message => console.warn(`Android stderr: ${message}`),
        }),
        loadAospRoboto({ fonts: self.fonts, defaultView: self }),
        apk,
        Promise.race([cache.ready.catch(() => {}), cacheBudget]),
        netBridge.ready(),
      ]);
      await cache.hydrate(module);
      module.waNetBridge = netBridge;
      const source = measureApkReads(apkSize, read);
      const started = bootForegroundActivity(module, { assets, packages, launch, size, locale, source, cache });
      abi = started.abi;
      await cache.flush(module);
      const bootHeapEndBytes = started.state.wasmHeapEndBytes;
      const scene = abi.scene;
      viewport = size;
      let display = size;
      let replacedCanvas, published;
      let layout = [], inputModal = false;
      compositor = await createSurfaceFlingerCompositor({
        module, scene, canvas, preferredBackend: backend, viewport: () => viewport,
        webviewLayout: {
          layout(...geometry) {
            layout.push(geometry);
            return true;
          },
          finishLayout(modal) { inputModal = modal; },
        },
        createOverlayCanvas: () => new OffscreenCanvas(1, 1),
        onCanvasChanged: next => { replacedCanvas = next; },
        onError: error => {
          stopWorkerPump();
          self.postMessage({ type: 'error', message: error?.stack ?? String(error) });
        },
        onVsync() {
          const { width, height, dpi: densityDpi } = compositor;
          if (width !== display.width || height !== display.height || densityDpi !== display.densityDpi) {
            display = { width, height, densityDpi };
            abi.resize(display);
          }
          layout = [];
          published = abi.tick(Math.max(0, performance.now() - startedAt));
          // Input and frame callbacks can start or wake guest threads.
          scheduleWorkerPump();
        },
        onPresented(packet, planeOrder, output, usedOutputs) {
          if (!published) return;
          const state = abi.state();
          const labels = sceneLabels(module, scene);
          const overlays = [];
          if (replacedCanvas) overlays.push({ plane: 0, order: 0, image: replacedCanvas.transferToImageBitmap() });
          for (let plane = 1; plane < output.length; ++plane) {
            if (usedOutputs[plane]) overlays.push({ plane, order: planeOrder[plane],
              image: output[plane].transferToImageBitmap() });
          }
          self.postMessage({
            type: 'frame', labels, layout, inputModal, overlays,
            inputRead: compositor.input.ring.readIndex,
            size: { width: packet.width, height: packet.height },
            state: { ...compositor.stats(), ...state, ...source.stats, ...cache.stats, bootHeapEndBytes,
              presentedFrames: compositor.frame,
              freeHeadroomBytes: state.wasmLinearBytes - state.wasmHeapEndBytes },
          }, overlays.map(({ image }) => image));
          cache.scheduleFlush(module);
        },
      });
      void watchNetwork(netBridge);
      return { memory: module.wasmMemory.buffer, networkSignals: netBridge.signals, input: module._wa_sf_input(scene),
        audioRing: module._wa_guest_audio_ring?.() >>> 0,
        webviewRequests: module._wa_sf_webview_requests(scene), webviewEvents: module._wa_sf_webview_events(scene) };
    } catch (error) {
      failed = true;
      dispose();
      throw error;
    }
  },
  start({ timeOrigin }) {
    startedAt = timeOrigin - performance.timeOrigin;
    compositor.start();
    pumping = true;
    scheduleWorkerPump();
  },
  resize({ size }) { viewport = size; },
  readWebViewFile({ id, url }) { return abi.readWebViewFile(id, url); },
  pixels() { return compositor.pixels(); },
  hold() { compositor.stop(); stopWorkerPump(); },
  async prepareShutdown() {
    compositor?.stop();
    stopWorkerPump();
    if (abi) await bootCache?.flush(abi.module);
  },
  async shutdown() {
    compositor?.stop();
    stopWorkerPump();
    try {
      if (abi) {
        const { module } = abi;
        compositor?.dispose();
        compositor = undefined;
        abi.dispose();
        abi = undefined;
        // Java shutdown hooks and native unmaps can write private files.
        await bootCache?.flush(module);
      }
    } finally {
      dispose();
    }
  },
});
