import { FramePacket, Memory } from './abi.mjs';

const layoutFields = [
  'published', 'frameLocks', 'frame0', 'frame1', 'frame2', 'bitmapReader', 'bitmapGeneration',
  'bitmapEntries', 'bitmapSlots', 'codecRequestsPointer', 'codecEvents', 'codecSignal', 'input',
  'vsync', 'fontMetrics', 'fontAdvances',
];

export function shareSurfaceFlingerScene(module, scene) {
  const pointer = module._malloc(layoutFields.length * 4) >>> 0;
  if (!pointer) throw new Error('Could not allocate SurfaceFlinger reader descriptor');
  try {
    const status = module._wa_sf_browser_scene(scene, pointer);
    if (status !== 0) throw new Error(`Could not share SurfaceFlinger scene (${status})`);
    const memory = module.wasmMemory.buffer;
    const layout = new Uint32Array(memory, pointer, layoutFields.length);
    return { memory, ...Object.fromEntries(layoutFields.map((name, index) => [name, layout[index]])) };
  } finally {
    module._free(pointer);
  }
}

export function sharedSurfaceFlingerReader(scene) {
  const words = new Uint32Array(scene.memory);
  const published = scene.published / 4, frameLocks = scene.frameLocks / 4;
  const bitmapReader = scene.bitmapReader / 4, bitmapEntries = scene.bitmapEntries / 4;
  const frames = [scene.frame0, scene.frame1, scene.frame2];
  const local = { HEAPU8: new Uint8Array(0) };
  const snapshot = new FramePacket(new Memory(local));
  const module = {
    HEAPU8: new Uint8Array(scene.memory),
    _wa_sf_input: () => scene.input,
    _wa_sf_vsync: () => scene.vsync,
    _wa_sf_font_metrics: () => scene.fontMetrics,
    _wa_sf_font_advances: () => scene.fontAdvances,
    _wa_sf_bitmaps: () => scene.bitmapEntries,
    _wa_sf_active_codec_requests: () => Atomics.load(words, scene.codecRequestsPointer / 4),
    _wa_sf_codec_events: () => scene.codecEvents,
    _wa_bitmap_generation: () => Atomics.load(words, scene.bitmapGeneration / 4),
    _wa_bitmap_acquire(_, id) {
      if (!id) return 0;
      for (let slot = bitmapEntries; slot < bitmapEntries + 2 * scene.bitmapSlots; slot += 2) {
        if (Atomics.load(words, slot) !== id) continue;
        const pointer = Atomics.load(words, slot + 1);
        if (!pointer) return 0;
        Atomics.store(words, bitmapReader, pointer);
        // The producer may have removed the view before we pinned it.
        if (Atomics.load(words, slot + 1) === pointer && words[pointer / 4] === id) return pointer;
        Atomics.store(words, bitmapReader, 0);
        return 0;
      }
      return 0;
    },
    _wa_bitmap_release: () => Atomics.store(words, bitmapReader, 0),
  };
  const shared = new FramePacket(new Memory(module));
  return {
    module,
    readFrame() {
      // Keep a local copy for lost acquisition races and release the shared
      // slot before interpreting display lists, submitting GPU work or posting messages.
      const index = Atomics.load(words, published);
      if (index === 0xffffffff) return null;
      const lock = frameLocks + index;
      const count = Atomics.load(words, lock);
      if (count < 0x7fffffff && Atomics.compareExchange(words, lock, count, count + 1) === count) {
        try {
          const pointer = frames[index];
          if (index === Atomics.load(words, published) && words[pointer / 4 + 3] !== snapshot.sequence) {
            shared.read(pointer);
            const size = words[pointer / 4 + 2];
            if (local.HEAPU8.length < size) local.HEAPU8 = new Uint8Array(2 ** Math.ceil(Math.log2(size)));
            local.HEAPU8.set(module.HEAPU8.subarray(pointer, pointer + size));
            snapshot.read(0);
          }
        } finally {
          Atomics.sub(words, lock, 1);
        }
      }
      return snapshot.sequence ? snapshot : null;
    },
  };
}

export const Vsync = 0, CodecProgress = 1;

export function signalCompositorProgress(signals, index) {
  Atomics.add(signals, index, 1);
  Atomics.notify(signals, index);
}
