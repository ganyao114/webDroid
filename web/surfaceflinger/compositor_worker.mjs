import { serveWorker } from '../workers/worker_rpc.mjs';
import { receiveSurfaceFonts } from './atlas_cache.mjs';
import { createSurfaceFlingerCompositor, prepareSurfaceFlingerGraphics } from './compositor.mjs';
import { CodecProgress, sharedSurfaceFlingerReader, signalCompositorProgress, Vsync } from './shared_scene.mjs';

let graphics, compositor, viewport, fontPort, codecSignal, codecWatch;

function errorMessage(error) {
  self.postMessage({ type: 'error', message: error?.stack ?? error?.message ?? String(error) });
}

async function watchCodec(instance, signal) {
  try {
    let observed = Atomics.load(signal, 0);
    while (codecSignal === signal) {
      instance.codec.pump();
      await Atomics.waitAsync(signal, 0, observed).value;
      observed = Atomics.load(signal, 0);
    }
  } catch (error) {
    errorMessage(error);
  }
}

serveWorker({
  async prepare({ canvas, backend, fonts }) {
    fontPort = fonts;
    receiveSurfaceFonts(fontPort);
    graphics = await prepareSurfaceFlingerGraphics(canvas, backend);
  },
  async open({ scene, size, signals, reportEveryFrame, reportLabels = true }) {
    viewport = size;
    codecSignal = new Int32Array(scene.memory, scene.codecSignal, 1);
    const { module, readFrame } = sharedSurfaceFlingerReader(scene);
    let sequence, labels, projectedLabels, layout = [], sentLayout, replacement, hadOverlays = false;
    let sentAt = -Infinity, replayStart;
    compositor = await createSurfaceFlingerCompositor({
      module, readFrame, graphics, reportLabels, viewport: () => viewport, maxPixelRatio: Infinity,
      webviewLayout: {
        beginLayout() { layout = []; },
        layout(...geometry) {
          layout.push(geometry);
          return true;
        },
      },
      createOverlayCanvas: () => new OffscreenCanvas(1, 1),
      onCanvasChanged: next => { replacement = next; },
      onError: errorMessage,
      onCodecProgress: () => { if (signals) signalCompositorProgress(signals, CodecProgress); },
      onVsync() {
        if (signals) signalCompositorProgress(signals, Vsync);
        replayStart = performance.now();
      },
      onPresented(packet, renderer, output, usedOutputs, drawn, presentedAt) {
        globalThis.waCompositorTiming?.push(presentedAt);
        globalThis.waCompositorVideoTiming?.push([presentedAt, renderer.textures.videoUploads]);
        const now = performance.now();
        let nextLabels;
        const found = renderer.labels;
        if (found && found !== projectedLabels) {
          projectedLabels = found;
          if (!labels || labels.length !== found.length || labels.some(({ text, x, y }, i) =>
            found[i].text !== text || found[i].x !== x || found[i].y !== y)) nextLabels = labels = found;
        }
        const hasOverlays = Boolean(replacement) || usedOutputs.some((used, plane) => plane > 0 && used);
        const overlays = drawn && (hasOverlays || hadOverlays) ? [] : undefined;
        if (!reportEveryFrame && packet.sequence === sequence && !nextLabels && !overlays &&
            layout === sentLayout && now - sentAt < 100) return;
        if (overlays) {
          if (replacement) overlays.push({ plane: 0, order: 0, image: replacement.transferToImageBitmap() });
          for (let plane = 1; plane < output.length; ++plane) {
            if (usedOutputs[plane]) overlays.push({ plane, order: renderer.planeOrder[plane],
              image: output[plane].transferToImageBitmap() });
          }
          hadOverlays = hasOverlays;
        }
        sequence = packet.sequence;
        sentLayout = layout;
        self.postMessage({
          type: 'frame', labels: nextLabels, layout, inputModal: renderer.inputModal, overlays,
          size: { width: packet.width, height: packet.height }, presentedAt, replayMs: now - replayStart,
          stats: { ...compositor.stats(), compositorWorker: true, presentedFrames: compositor.frame,
            sceneSequence: sequence, codecPlaying: compositor.codec.playing },
        }, overlays?.map(({ image }) => image) ?? []);
        sentAt = now;
      },
    });
    graphics = undefined;
    codecWatch = watchCodec(compositor, codecSignal);
    return { ...compositor.stats(), compositorWorker: true, presentedFrames: 0 };
  },
  start() { compositor.start(); },
  stop() { compositor?.stop(); },
  resize({ size }) { viewport = size; },
  pixels() { return compositor.pixels(); },
  async shutdown() {
    compositor?.stop();
    const signal = codecSignal;
    codecSignal = undefined;
    if (codecWatch) {
      signalCompositorProgress(signal, 0);
      await codecWatch;
      codecWatch = undefined;
    }
    compositor?.dispose();
    graphics?.backend.dispose();
    graphics = undefined;
    compositor = undefined;
    fontPort?.close();
  },
});
