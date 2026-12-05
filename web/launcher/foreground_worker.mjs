import { Memory } from '../surfaceflinger/abi.mjs';
import { loadAospRoboto, shareSurfaceFonts } from '../surfaceflinger/atlas_cache.mjs';
import { AndroidInputWriter } from '../surfaceflinger/input_ime.mjs';
import { CodecProgress, shareSurfaceFlingerScene, signalCompositorProgress, Vsync } from '../surfaceflinger/shared_scene.mjs';
import { connectWorkerHost } from '../workers/worker_host.mjs';
import { serveWorker } from '../workers/worker_rpc.mjs';
import { javaJitCacheAbi, measureApkReads } from './abi_helpers.mjs';
import { apkStagingDirectory, loadAndroidSystem } from './assets.mjs';
import { createBootCache } from './boot_cache.mjs';
import { ElfCache } from './elf_cache.mjs';
import { bootForegroundActivity, foregroundViewport } from './foreground_java_apk.mjs';
import { createNetBridge } from './net_bridge.mjs';
import { BridgeState, Signal } from './net_bridge_protocol.mjs';

let preparing, module, abi, access, bootCache, elfCache, netBridge, viewport, state, frameInfo, startedAt, tickGuest;
let input, compositorSignals, releaseFonts, refreshState, elfFlushTimer;
let workerMessage, workerMessageId = 0, workerTimer, workerTimerAt = Infinity;
let pumping = false, guestWork, pendingTick = false;
let workerPumpChannel, yieldChannel, resumeGuest;
const noWorkerWakeup = 0x7fffffff;
const frameInterval = 1000 / 60;
let pendingPump = noWorkerWakeup;
let lastTick = -Infinity;
const yieldForeground = () => new Promise(resolve => {
  resumeGuest = resolve;
  yieldChannel.port2.postMessage(0);
});

function startWorkerChannels() {
  workerPumpChannel = new MessageChannel();
  workerPumpChannel.port1.onmessage = ({ data }) => {
    if (data !== workerMessage) return;
    workerMessage = undefined;
    pumpWorkers();
  };
  yieldChannel = new MessageChannel();
  yieldChannel.port1.onmessage = () => {
    const resume = resumeGuest;
    resumeGuest = undefined;
    resume();
  };
}

function stopWorkerPump() {
  pumping = false;
  clearTimeout(workerTimer);
  workerTimer = undefined;
  workerTimerAt = Infinity;
  workerMessage = undefined;
  pendingTick = false;
  pendingPump = noWorkerWakeup;
  if (compositorSignals) {
    signalCompositorProgress(compositorSignals, Vsync);
    signalCompositorProgress(compositorSignals, CodecProgress);
  }
}

function hasPendingInput() {
  const { ring } = input;
  return ring.writeIndex !== ring.readIndex;
}

function runTick() {
  pendingTick = false;
  lastTick = performance.now();
  runGuest(tickGuest);
}

function reportGuestError(error) {
  if (!pumping) return;
  stopWorkerPump();
  self.postMessage({ type: 'error', message: error?.stack ?? String(error) });
}

function runGuest(work, workerTurn = false) {
  // A JNI call can keep a native stack live across a browser turn. Keep
  // guest execution serialized while the compositor presents committed frames.
  const finish = nextWake => {
    guestWork = undefined;
    const delay = Math.min(nextWake, pendingPump);
    pendingPump = noWorkerWakeup;
    // Give a due frame the next turn after a worker slice, and give runnable
    // workers a turn between frames even when input and vsync are both busy.
    if (pumping && pendingTick && (workerTurn || delay !== 0)) runTick();
    scheduleWorkerPump(delay);
  };
  guestWork = work().then(finish, error => {
    try { reportGuestError(error); }
    finally { finish(noWorkerWakeup); }
  });
}

async function pumpGuestWorkers() {
  const frames = frameInfo.frames;
  const timing = globalThis.waDbtTiming;
  const start = timing && performance.now();
  const delay = await abi.pumpWorkersAsync();
  if (timing) timing.pumps.push(performance.now() - start);
  if (pendingTick) {
    // A suspended native pump can already have run the queued Java frame.
    refreshState();
    if (frameInfo.frames !== frames && !hasPendingInput()) pendingTick = false;
  }
  return delay;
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

async function watchInput(reader) {
  let write = reader.ring.writeIndex;
  while (pumping && reader === input) {
    if (write !== reader.ring.readIndex && !frameInfo.mainThreadWaiting && performance.now() - lastTick >= frameInterval) {
      pendingTick = true;
      if (!guestWork) runTick();
    }
    await reader.waitForWrite(write);
    write = reader.ring.writeIndex;
  }
}

async function watchCompositor(index, onProgress) {
  const signals = compositorSignals;
  let observed = Atomics.load(signals, index);
  while (pumping && signals === compositorSignals) {
    await Atomics.waitAsync(signals, index, observed).value;
    observed = Atomics.load(signals, index);
    if (pumping && signals === compositorSignals) onProgress();
  }
}

function onVsync() {
  // An input wake can already have run the tick for this presentation.
  const now = performance.now();
  if (now - lastTick < frameInterval / 2) return;
  pendingTick = true;
  if (!guestWork) runTick();
  else {
    abi.queueFrame(Math.max(0, now - startedAt));
    // A suspended native worker can run a guest frame before it returns.
    refreshState();
  }
}

async function watchNetwork(bridge) {
  const { signals } = bridge;
  let observed = Atomics.load(signals, Signal.FOREGROUND);
  while (netBridge === bridge && Atomics.load(signals, Signal.STATE) !== BridgeState.CLOSED) {
    await Atomics.waitAsync(signals, Signal.FOREGROUND, observed).value;
    observed = Atomics.load(signals, Signal.FOREGROUND);
    if (netBridge === bridge) {
      bridge.pump();
      scheduleWorkerPump();
    }
  }
}

function flushElfCache(force = false) {
  if (force || frameInfo?.videoActive) {
    clearTimeout(elfFlushTimer);
    elfFlushTimer = undefined;
    if (force) return elfCache?.flush();
    return;
  }
  // The compositor signals before drawing. Wait for the boot scene to have
  // presented before scheduling an idle write.
  if (!compositorSignals || Atomics.load(compositorSignals, Vsync) <= 1) return;
  if (elfFlushTimer !== undefined) return;
  elfFlushTimer = setTimeout(() => {
    elfFlushTimer = undefined;
    if (!frameInfo?.videoActive) void elfCache?.flush();
  }, 5_000);
}

function dispose() {
  clearTimeout(elfFlushTimer);
  elfFlushTimer = undefined;
  stopWorkerPump();
  bootCache?.close();
  elfCache?.close();
  bootCache = undefined;
  elfCache = undefined;
  if (module) delete module.waApkInflateCache;
  try {
    releaseFonts?.();
  } finally {
    try {
      abi?.dispose();
    } finally {
      netBridge?.close();
      access?.close();
      for (const channel of [workerPumpChannel, yieldChannel]) {
        channel?.port1.close();
        channel?.port2.close();
      }
      workerPumpChannel = yieldChannel = resumeGuest = undefined;
      input = compositorSignals = releaseFonts = refreshState = undefined;
      preparing = module = abi = access = netBridge = state = frameInfo = tickGuest = undefined;
    }
  }
}

serveWorker({
  prepare({ initialMemory, workerPort }) {
    try {
      // Create helpers, including Emscripten pthreads, under the page.
      // Blink can discard child exit notifications during nested worker teardown.
      self.Worker = connectWorkerHost(workerPort);
      startWorkerChannels();
      const bridge = netBridge = createNetBridge();
      preparing = Promise.all([
        loadAndroidSystem({
          largeApk: true,
          initialMemory,
          yieldForeground,
          wakeNativeWorkers,
          waitForNetwork: (...args) => bridge.waitForClientSignalAsync(...args),
          printErr: message => console.warn(`Android stderr: ${message}`),
        }),
        loadAospRoboto({ fonts: self.fonts, defaultView: self }),
        bridge.ready(),
      ]).then(([runtime]) => runtime);
      // Open awaits preparation after starting the storage reads.
      void preparing.catch(() => {});
    } catch (error) {
      dispose();
      throw error;
    }
  },
  async open({ stagedName, apkKey, size, assets, packages, launch, locale, fonts, signals }) {
    const preBootStart = performance.now();
    let failed = false;
    try {
      const readyModule = preparing;
      releaseFonts = shareSurfaceFonts(fonts);
      // Some browsers can open OPFS handles in a worker but cannot clone them from the page.
      const root = await navigator.storage.getDirectory();
      const staging = await root.getDirectoryHandle(apkStagingDirectory);
      const handle = await staging.getFileHandle(stagedName);
      const apk = handle.createSyncAccessHandle({ mode: 'read-only' }).then(opened => {
        if (failed) {
          opened.close();
          return;
        }
        access = opened;
        return { size: opened.getSize(), read: (target, offset) => opened.read(target, { at: offset }) };
      });
      const cache = bootCache = createBootCache(launch.package, apk, {
        apkKey, dex: true, appData: true, nativeWorkers: globalThis.crossOriginIsolated,
        readJitOnWorker: true,
        javaJit: {
          abi: () => readyModule.then(javaJitCacheAbi),
          classpath: [assets.frameworkDex, assets.fallbackDex].filter(Boolean),
        },
      });
      const elves = elfCache = new ElfCache(apkKey, handle);
      void apk.catch(() => {});
      module = await readyModule;
      preparing = undefined;
      module._wa_kern_set_ui_thread(1);
      module.waNetBridge = netBridge;
      // Bound the wait for optional artifacts independently of app data restoration.
      let cacheTimer;
      const preloadBudget = new Promise(resolve => { cacheTimer = setTimeout(resolve, 250); });
      const elfPreload = Promise.race([elves.ready, preloadBudget]);
      const [{ size: apkSize, read }] = await Promise.all([apk, cache.hydrate(module, preloadBudget), elfPreload])
        .finally(() => clearTimeout(cacheTimer));
      module.waDbtApkHandle = handle;
      module.waApkInflateCache = elves;
      if (module.waDbtNativeWake) cache.jit?.connectNativeWorkers(module);
      const source = { ...measureApkReads(apkSize, read), workerReadable: true };
      cache.stats.preBootMs = performance.now() - preBootStart;
      const started = bootForegroundActivity(module, { assets, packages, launch, size, locale, source, cache });
      abi = started.abi;
      const bootHeapEndBytes = started.state.wasmHeapEndBytes;
      const scene = abi.scene;
      const compositorScene = shareSurfaceFlingerScene(module, scene);
      compositorSignals = signals;
      input = new AndroidInputWriter(new Memory(module), compositorScene.input);
      viewport = size;
      let display = foregroundViewport(size, started.state.orientation);
      state = started.state;
      frameInfo = abi.frameInfo();
      let sentState, sentFrameInfo, sentAt = -Infinity;
      let refreshedAt = performance.now();
      let activityRevision = frameInfo.activityRevision;
      tickGuest = async () => {
        const { width, height, densityDpi } = foregroundViewport(viewport, frameInfo.orientation);
        if (width !== display.width || height !== display.height || densityDpi !== display.densityDpi) {
          display = { width, height, densityDpi };
          abi.resize(display);
        }
        const timing = globalThis.waDbtTiming;
        const start = performance.now();
        await abi.tickAsync(Math.max(0, start - startedAt));
        if (timing) timing.ticks.push(performance.now() - start);
        refreshState();
        // A frame can wake Java, native threads, or media even after an idle pump.
        return 0;
      };
      refreshState = () => {
        frameInfo = abi.frameInfo();
        const now = performance.now();
        if (frameInfo.activityRevision !== activityRevision || now - refreshedAt >= 200) {
          state = abi.state();
          activityRevision = frameInfo.activityRevision;
          refreshedAt = now;
        }
        if (state === sentState && now - sentAt < 200 &&
            frameInfo.inputEventsProcessed === sentFrameInfo.inputEventsProcessed &&
            frameInfo.imeFocused === sentFrameInfo.imeFocused &&
            frameInfo.mainThreadWaiting === sentFrameInfo.mainThreadWaiting &&
            frameInfo.finishing === sentFrameInfo.finishing &&
            frameInfo.videoActive === sentFrameInfo.videoActive) return;
        cache.scheduleFlush(module, () => frameInfo.videoActive);
        void flushElfCache();
        self.postMessage({
          type: 'state', snapshot: state !== sentState ? state : undefined,
          state: { ...frameInfo, ...source.stats, ...cache.stats, ...elves.stats, bootHeapEndBytes,
            freeHeadroomBytes: state.wasmLinearBytes - state.wasmHeapEndBytes },
        });
        sentAt = now;
        sentFrameInfo = frameInfo;
        sentState = state;
      };
      void watchNetwork(netBridge);
      return { compositorScene, display, orientation: frameInfo.orientation, networkSignals: netBridge.signals,
        startupPending: state.startupPending,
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
    refreshState();
    void watchInput(input);
    void watchCompositor(Vsync, onVsync).catch(reportGuestError);
    void watchCompositor(CodecProgress, scheduleWorkerPump);
    scheduleWorkerPump();
  },
  resize({ size }) { viewport = size; },
  readWebViewFile({ id, url }) { return abi.readWebViewFile(id, url); },
  hold() { stopWorkerPump(); },
  flushAppData() {
    if (abi && bootCache) return Promise.all([bootCache.flushAppData(abi.module), bootCache.flushJavaJit(abi.module),
      bootCache.jit?.flush(), flushElfCache(true)]);
  },
  async prepareShutdown() {
    stopWorkerPump();
    bootCache?.stopScheduling();
    if (guestWork) await Promise.race([guestWork, new Promise(resolve => setTimeout(resolve, 1500))]);
    // A suspended JNI call can still be draining I/O. Save the files already
    // visible to the guest before waiting for that call to finish.
    if (abi && bootCache) {
      let appDataSaved = false;
      let timeout;
      try {
        const appData = bootCache.flushAppData(abi.module, { required: true })
          ?.then(() => { appDataSaved = true; });
        const artifacts = Promise.resolve().then(() => Promise.all([bootCache.flushBoot(abi.module), flushElfCache(true)]));
        await Promise.race([Promise.allSettled([appData, artifacts]), new Promise(resolve => {
          timeout = setTimeout(resolve, 7000);
        })]);
      } finally {
        clearTimeout(timeout);
      }
      return appDataSaved;
    }
  },
  async drain() {
    stopWorkerPump();
    await guestWork;
  },
  async shutdown() {
    stopWorkerPump();
    bootCache?.stopScheduling();
    await guestWork;
    try {
      if (abi) {
        const { module } = abi;
        try {
          // DEX cache writes can still hold ranges owned by the guest VM.
          await bootCache?.flushBoot(module);
        } finally {
          delete module.waJavaJitCache;
          try {
            await abi.disposeAsync();
          } finally {
            abi = undefined;
            // Include writes and ELF accesses made by shutdown hooks and unmaps.
            await Promise.all([bootCache?.flushAppData(module, { required: true }),
              bootCache?.jit?.flush(), flushElfCache(true)]);
          }
        }
      }
    } finally {
      dispose();
    }
  },
});
