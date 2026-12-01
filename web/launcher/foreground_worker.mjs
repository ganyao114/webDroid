import { loadAospRoboto } from '../surfaceflinger/atlas_cache.mjs';
import { createSurfaceFlingerCompositor } from '../surfaceflinger/compositor.mjs';
import { serveWorker } from '../workers/worker_rpc.mjs';
import { measureApkReads } from './abi_helpers.mjs';
import { loadAndroidSystem } from './assets.mjs';
import { createBootCache } from './boot_cache.mjs';
import { bootForegroundActivity, foregroundViewport } from './foreground_java_apk.mjs';
import { createNetBridge } from './net_bridge.mjs';
import { BridgeState, Signal } from './net_bridge_protocol.mjs';
import { SceneLabelReader } from './scene_labels.mjs';

let abi, compositor, access, bootCache, netBridge, viewport, state, frameInfo, startedAt, tickGuest;
let workerMessage, workerMessageId = 0, workerTimer, workerTimerAt = Infinity;
let pumping = false, guestWork, pendingTick = false;
const noWorkerWakeup = 0x7fffffff;
const frameInterval = 1000 / 60;
let pendingPump = noWorkerWakeup;
let lastTick = -Infinity;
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
  workerTimerAt = Infinity;
  workerMessage = undefined;
  pendingTick = false;
  pendingPump = noWorkerWakeup;
}

function hasPendingInput() {
  const { ring } = compositor.input;
  return ring.writeIndex !== ring.readIndex;
}

function runTick() {
  pendingTick = false;
  lastTick = performance.now();
  runGuest(tickGuest);
}

function runGuest(work, workerTurn = false) {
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
    // Give a due frame the next turn after a worker slice, and give runnable
    // workers a turn between frames even when input and vsync are both busy.
    if (pumping && pendingTick && (workerTurn || delay !== 0)) runTick();
    scheduleWorkerPump(delay);
  });
}

async function pumpGuestWorkers() {
  compositor.codec.pump();
  const timing = globalThis.waDbtTiming;
  const start = timing && performance.now();
  const delay = await abi.pumpWorkersAsync();
  if (timing) timing.pumps.push(performance.now() - start);
  compositor.codec.pump();
  scheduleWorkerPump(delay);
}

function pumpWorkers() {
  workerTimer = undefined;
  workerTimerAt = Infinity;
  if (!pumping) return;
  if (guestWork) {
    pendingPump = 0;
    return;
  }
  runGuest(pumpGuestWorkers, true);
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
    workerTimerAt = Infinity;
    workerMessage = ++workerMessageId;
    workerPumpChannel.port2.postMessage(workerMessage);
  } else {
    const due = performance.now() + delay;
    if (due < workerTimerAt) {
      clearTimeout(workerTimer);
      workerTimerAt = due;
      workerTimer = setTimeout(pumpWorkers, delay);
    }
  }
}

function wakeNativeWorkers() {
  if (!pumping) return;
  if (guestWork) {
    pendingPump = 0;
    return;
  }
  // The shared foreground signal already delivered a browser turn.
  clearTimeout(workerTimer);
  workerMessage = undefined;
  pumpWorkers();
}

async function watchInput(input) {
  if (!(input.ring.memory.buffer instanceof SharedArrayBuffer)) return;
  let write = input.ring.writeIndex;
  while (pumping && compositor?.input === input) {
    if (hasPendingInput() && !frameInfo.mainThreadWaiting && performance.now() - lastTick >= frameInterval) {
      pendingTick = true;
      if (!guestWork) runTick();
    }
    await input.waitForWrite(write);
    write = input.ring.writeIndex;
  }
}

async function watchNetwork(bridge) {
  const { signals } = bridge;
  let observed = Atomics.load(signals, Signal.CLIENT);
  while (netBridge === bridge && Atomics.load(signals, Signal.STATE) !== BridgeState.CLOSED) {
    await Atomics.waitAsync(signals, Signal.CLIENT, observed).value;
    observed = Atomics.load(signals, Signal.CLIENT);
    if (netBridge === bridge) {
      bridge.pump();
      scheduleWorkerPump();
    }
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
      compositor = abi = access = netBridge = state = frameInfo = tickGuest = undefined;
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
          wakeNativeWorkers,
          waitForNetwork: (...args) => netBridge.waitForClientSignalAsync(...args),
          // Guest libraries use stderr for diagnostics and startup messages.
          // ABI failures propagate as worker errors with the foreground status.
          printErr: message => console.warn(`Android stderr: ${message}`),
        }),
        loadAospRoboto({ fonts: self.fonts, defaultView: self }),
        apk,
        Promise.race([cache.ready.catch(() => {}), cacheBudget]),
        netBridge.ready(),
      ]);
      module._wa_kern_set_ui_thread(1);
      await cache.hydrate(module);
      module.waNetBridge = netBridge;
      module.waDbtApkHandle = handle;
      const source = { ...measureApkReads(apkSize, read), workerReadable: true };
      const started = bootForegroundActivity(module, { assets, packages, launch, size, locale, source, cache });
      abi = started.abi;
      const bootHeapEndBytes = started.state.wasmHeapEndBytes;
      const scene = abi.scene;
      viewport = size;
      let display = foregroundViewport(size, started.state.orientation);
      state = started.state;
      frameInfo = abi.frameInfo();
      let replacedCanvas, labelSequence, labels, sentState, sentFrameInfo, sentAt = -Infinity;
      const labelReader = new SceneLabelReader();
      let refreshedAt = -Infinity;
      let activityRevision = frameInfo.activityRevision;
      let layout = [], inputModal = false;
      tickGuest = async () => {
        const { width, height, dpi: densityDpi } = compositor;
        if (width !== display.width || height !== display.height || densityDpi !== display.densityDpi) {
          display = { width, height, densityDpi };
          abi.resize(display);
        }
        const timing = globalThis.waDbtTiming;
        const start = performance.now();
        const changed = await abi.tickAsync(Math.max(0, start - startedAt));
        if (timing) timing.ticks.push(performance.now() - start);
        if (changed) frameInfo = abi.frameInfo();
        const now = performance.now();
        if (frameInfo.activityRevision !== activityRevision || now - refreshedAt >= 200) {
          state = abi.state();
          activityRevision = frameInfo.activityRevision;
          refreshedAt = now;
        }
        // A frame can wake Java, native threads, or media even after an idle pump.
        scheduleWorkerPump();
      };
      compositor = await createSurfaceFlingerCompositor({
        module, scene, canvas, preferredBackend: backend,
        viewport: () => foregroundViewport(viewport, frameInfo.orientation),
        webviewLayout: {
          beginLayout() { layout = []; },
          layout(...geometry) {
            layout.push(geometry);
            return true;
          },
          finishLayout(modal) { inputModal = modal; },
        },
        createOverlayCanvas: () => new OffscreenCanvas(1, 1),
        onCanvasChanged: next => { replacedCanvas = next; },
        onCodecProgress: () => scheduleWorkerPump(),
        onError: error => {
          stopWorkerPump();
          self.postMessage({ type: 'error', message: error?.stack ?? String(error) });
        },
        onVsync() {
          // An input wake can already have run the tick for this presentation.
          if (performance.now() - lastTick < frameInterval / 2) return;
          pendingTick = true;
          if (!guestWork) runTick();
          else abi.queueFrame(Math.max(0, performance.now() - startedAt));
        },
        onPresented(packet, planeOrder, output, usedOutputs, drawn) {
          if (!state) return;
          frameInfo = abi.frameInfo();
          const now = performance.now();
          cache.scheduleFlush(module, () => frameInfo.videoActive || compositor.codec.playing);
          if (!drawn && state === sentState && now - sentAt < 200 &&
              frameInfo.inputEventsProcessed === sentFrameInfo.inputEventsProcessed &&
              frameInfo.imeFocused === sentFrameInfo.imeFocused &&
              frameInfo.mainThreadWaiting === sentFrameInfo.mainThreadWaiting &&
              frameInfo.finishing === sentFrameInfo.finishing &&
              frameInfo.videoActive === sentFrameInfo.videoActive) return;
          const stats = compositor.stats();
          let nextLabels;
          if (packet.sequence !== labelSequence) {
            labelSequence = packet.sequence;
            const found = labelReader.read(packet);
            if (!labels || labels.length !== found.length || labels.some(({ text, x, y }, i) =>
              found[i].text !== text || found[i].x !== x || found[i].y !== y)) nextLabels = labels = found;
          }
          const overlays = drawn ? [] : undefined;
          if (overlays) {
            if (replacedCanvas) overlays.push({ plane: 0, order: 0, image: replacedCanvas.transferToImageBitmap() });
            for (let plane = 1; plane < output.length; ++plane) {
              if (usedOutputs[plane]) overlays.push({ plane, order: planeOrder[plane],
                image: output[plane].transferToImageBitmap() });
            }
          }
          self.postMessage({
            type: 'frame', labels: nextLabels, layout, inputModal, overlays,
            inputRead: frameInfo.inputEventsProcessed,
            size: { width: packet.width, height: packet.height },
            snapshot: state !== sentState ? state : undefined,
            state: { ...stats, ...frameInfo, ...source.stats, ...cache.stats, bootHeapEndBytes,
              sceneSequence: packet.sequence,
              presentedFrames: compositor.frame,
              freeHeadroomBytes: state.wasmLinearBytes - state.wasmHeapEndBytes },
          }, overlays?.map(({ image }) => image));
          sentAt = now;
          sentFrameInfo = frameInfo;
          sentState = state;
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
    pumping = true;
    lastTick = -Infinity;
    compositor.start();
    void watchInput(compositor.input);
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
