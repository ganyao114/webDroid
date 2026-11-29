import { loadAospRoboto } from '../surfaceflinger/atlas_cache.mjs';
import { createSurfaceFlingerCompositor } from '../surfaceflinger/compositor.mjs';
import { serveWorker } from '../workers/worker_rpc.mjs';
import { measureApkReads } from './abi_helpers.mjs';
import { loadAndroidSystem } from './assets.mjs';
import { createBootCache } from './boot_cache.mjs';
import { bootForegroundActivity, foregroundViewport } from './foreground_java_apk.mjs';
import { createNetBridge } from './net_bridge.mjs';
import { BridgeState, Signal } from './net_bridge_protocol.mjs';
import { sceneLabels } from './scene_labels.mjs';

let abi, compositor, access, bootCache, netBridge, viewport, state, startedAt, workerTimer;
let workerMessage, workerMessageId = 0, pumping = false, guestWork, pendingTick;
const noWorkerWakeup = 0x7fffffff;
let pendingPump = noWorkerWakeup;
const workerPumpChannel = new MessageChannel();
const yieldChannel = new MessageChannel();
let resumeGuest;
yieldChannel.port1.onmessage = () => {
  const resume = resumeGuest;
  resumeGuest = undefined;
  resume();
};
const yieldForeground = () => new Promise(resolve => {
  resumeGuest = resolve;
  yieldChannel.port2.postMessage(0);
});

function stopWorkerPump() {
  pumping = false;
  clearTimeout(workerTimer);
  workerTimer = undefined;
  workerMessage = undefined;
  pendingTick = undefined;
  pendingPump = noWorkerWakeup;
}

function runGuest(work) {
  // A JNI call can keep a native stack live across a browser turn. Keep
  // guest execution serialized while the compositor presents committed frames.
  guestWork = work().catch(error => {
    stopWorkerPump();
    compositor.stop();
    self.postMessage({ type: 'error', message: error?.stack ?? String(error) });
  }).finally(() => {
    guestWork = undefined;
    const delay = pendingPump;
    pendingPump = noWorkerWakeup;
    // A slow tick can leave another tick queued every turn. Give due worker
    // work a turn between ticks so network and managed callbacks can progress.
    if (pendingTick && pumping && (work === pumpGuestWorkers || delay !== 0)) {
      const tick = pendingTick;
      pendingTick = undefined;
      runGuest(tick);
    }
    scheduleWorkerPump(delay);
  });
}

async function pumpGuestWorkers() {
  compositor.codec.pump();
  const delay = await abi.pumpWorkersAsync();
  compositor.codec.pump();
  scheduleWorkerPump(delay);
}

function pumpWorkers() {
  workerTimer = undefined;
  if (!pumping) return;
  if (guestWork) {
    pendingPump = 0;
    return;
  }
  runGuest(pumpGuestWorkers);
}

workerPumpChannel.port1.onmessage = ({ data }) => {
  if (data !== workerMessage) return;
  workerMessage = undefined;
  pumpWorkers();
};

function scheduleWorkerPump(delay = 0) {
  if (!pumping || delay === noWorkerWakeup) return;
  if (guestWork) {
    pendingPump = Math.min(pendingPump, delay);
    return;
  }
  if (workerMessage !== undefined) return;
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
      compositor = abi = access = netBridge = state = undefined;
    }
  }
}

serveWorker({
  async open({ handle, canvas, size, assets, packages, launch, locale, backend, initialMemory }) {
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
          initialMemory,
          yieldForeground,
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
      const bootHeapEndBytes = started.state.wasmHeapEndBytes;
      const scene = abi.scene;
      viewport = size;
      let display = foregroundViewport(size, started.state.orientation);
      state = started.state;
      let replacedCanvas, inputRead, labelSequence, labels = [];
      let layout = [], inputModal = false;
      compositor = await createSurfaceFlingerCompositor({
        module, scene, canvas, preferredBackend: backend,
        viewport: () => foregroundViewport(viewport, state.orientation),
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
          layout = [];
          const tick = async () => {
            const { width, height, dpi: densityDpi } = compositor;
            if (width !== display.width || height !== display.height || densityDpi !== display.densityDpi) {
              display = { width, height, densityDpi };
              abi.resize(display);
            }
            if (await abi.tickAsync(Math.max(0, performance.now() - startedAt))) {
              state = abi.state();
              inputRead = compositor.input.ring.readIndex;
            }
            scheduleWorkerPump();
          };
          if (guestWork || pendingTick) pendingTick = tick;
          else runGuest(tick);
        },
        onPresented(packet, planeOrder, output, usedOutputs) {
          if (!state) return;
          if (packet.sequence !== labelSequence) {
            labels = sceneLabels(module, scene);
            labelSequence = packet.sequence;
          }
          const overlays = [];
          if (replacedCanvas) overlays.push({ plane: 0, order: 0, image: replacedCanvas.transferToImageBitmap() });
          for (let plane = 1; plane < output.length; ++plane) {
            if (usedOutputs[plane]) overlays.push({ plane, order: planeOrder[plane],
              image: output[plane].transferToImageBitmap() });
          }
          self.postMessage({
            type: 'frame', labels, layout, inputModal, overlays,
            inputRead,
            size: { width: packet.width, height: packet.height },
            state: { ...compositor.stats(), ...state, ...source.stats, ...cache.stats, bootHeapEndBytes,
              presentedFrames: compositor.frame,
              freeHeadroomBytes: state.wasmLinearBytes - state.wasmHeapEndBytes },
          }, overlays.map(({ image }) => image));
          cache.scheduleFlush(module, () => state.videoActive || compositor.codec.playing);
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
  flushAppData() { if (abi) return bootCache?.flushAppData(abi.module); },
  async prepareShutdown() {
    compositor?.stop();
    stopWorkerPump();
    bootCache?.stopScheduling();
    if (guestWork) await Promise.race([guestWork, new Promise(resolve => setTimeout(resolve, 1500))]);
    // A suspended JNI call can still be draining I/O. Save the files already
    // visible to the guest before waiting for that call to finish.
    if (abi && bootCache) {
      let timeout;
      try {
        // A slow optional DEX write must leave time for the final app-data commit.
        await Promise.race([bootCache.flush(abi.module), new Promise(resolve => {
          timeout = setTimeout(resolve, 7000);
        })]);
      } finally {
        clearTimeout(timeout);
      }
    }
  },
  async shutdown() {
    compositor?.stop();
    stopWorkerPump();
    bootCache?.stopScheduling();
    await guestWork;
    try {
      if (abi) {
        const { module } = abi;
        bootCache?.closeBootArtifacts();
        try {
          await abi.disposeAsync();
        } finally {
          abi = undefined;
          try { compositor?.dispose(); }
          finally {
            compositor = undefined;
            // Java shutdown hooks and native unmaps can write private files.
            await bootCache?.flushAppData(module, { required: true });
          }
        }
      }
    } finally {
      dispose();
    }
  },
});
