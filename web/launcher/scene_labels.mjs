import { checkedRecordSize, Flag, FramePacket, MAX_LAYERS, Memory, Op, Surface } from '../surfaceflinger/abi.mjs';
import { bounds, compose, translate } from '../surfaceflinger/display_list.mjs';

// Launcher3 may wrap or shorten an app's label to fit its cell.
export function matchesDrawnLabel(drawn, title) {
  if (drawn === title) return true;
  const prefix = drawn.trimEnd();
  return prefix.length > 0 && (title.startsWith(prefix + ' ') ||
    (prefix.length > 1 && prefix.endsWith('…') && title.startsWith(prefix.slice(0, -1))));
}

const identity = Float64Array.of(1, 0, 0, 1, 0, 0);
const radians = Math.PI / 180;
const decoder = new TextDecoder('utf-8', { fatal: true, ignoreBOM: true });
const readers = new WeakMap();

export class SceneLabelReader {
  constructor() {
    this.layers = new Map();
    this.states = Array.from({ length: MAX_LAYERS }, () => ({ matrix: new Float64Array(6), visible: false,
      inputTransparent: false }));
    this.matrix = new Float64Array(6);
    this.clip = new Float64Array(4);
    this.rect = new Float64Array(4);
    this.stack = [];
    this.text = new Map();
  }

  read(packet) {
    const memory = packet.memory;
    const { layers, states } = this;
    layers.clear();
    const labels = [];
    const nextText = new Map();
    for (let index = 0; index < packet.count; ++index) {
      const layer = packet.layer(index);
      const id = memory.u32(layer);
      const parent = layers.get(memory.u32(layer + 4));
      const state = states[index];
      layers.set(id, state);
      const flags = memory.u32(layer + 76);
      state.visible = (parent?.visible ?? true) && Boolean(flags & Flag.VISIBLE) && memory.f32(layer + 48) > 0;
      if (!state.visible) continue;
      state.inputTransparent = parent?.inputTransparent || Boolean(flags & Flag.INPUT_TRANSPARENT);
      const angle = memory.f32(layer + 44) * radians;
      const cos = Math.cos(angle), sin = Math.sin(angle);
      const sx = memory.f32(layer + 36), sy = memory.f32(layer + 40);
      const matrix = state.matrix;
      compose(matrix, parent?.matrix ?? identity, cos * sx, sin * sx, -sin * sy, cos * sy,
        memory.f32(layer + 12), memory.f32(layer + 16));
      translate(matrix, -memory.f32(layer + 28), -memory.f32(layer + 32));
      if (state.inputTransparent || memory.u32(layer + 80) !== Surface.DISPLAY_LIST) continue;
      const start = packet.list(layer);
      const layerText = [];
      this.readList(memory, start, start + memory.u32(layer + 92), matrix, packet,
        labels, this.text.get(id), layerText);
      if (layerText.length) nextText.set(id, layerText);
    }
    this.text = nextText;
    return labels;
  }

  readList(memory, start, end, layerMatrix, packet, labels, previous, text) {
    const { matrix, clip, rect, stack } = this;
    matrix.set(layerMatrix);
    clip[0] = clip[1] = 0;
    clip[2] = packet.width;
    clip[3] = packet.height;
    let depth = 0, textIndex = 0;
    for (let offset = start; offset < end;) {
      const next = offset + checkedRecordSize(memory, offset, end);
      const args = offset + 4;
      switch (memory.u16(offset)) {
        case Op.SAVE: {
          const saved = stack[depth] ??= new Float64Array(10);
          saved.set(matrix);
          saved.set(clip, 6);
          ++depth;
          break;
        }
        case Op.RESTORE: {
          const saved = stack[--depth];
          for (let i = 0; i < 6; ++i) matrix[i] = saved[i];
          for (let i = 0; i < 4; ++i) clip[i] = saved[i + 6];
          break;
        }
        case Op.TRANSLATE: translate(matrix, memory.f32(args), memory.f32(args + 4)); break;
        case Op.SCALE: {
          const sx = memory.f32(args), sy = memory.f32(args + 4);
          compose(matrix, matrix, sx, 0, 0, sy, 0, 0);
          break;
        }
        case Op.ROTATE: {
          const angle = memory.f32(args) * radians;
          const cos = Math.cos(angle), sin = Math.sin(angle);
          const x = memory.f32(args + 4), y = memory.f32(args + 8);
          translate(matrix, x, y);
          compose(matrix, matrix, cos, sin, -sin, cos, 0, 0);
          translate(matrix, -x, -y);
          break;
        }
        case Op.CLIP_RECT: case Op.CLIP_ROUND: {
          const x = memory.f32(args), y = memory.f32(args + 4);
          bounds(rect, matrix, x, y, memory.f32(args + 8) - x, memory.f32(args + 12) - y);
          clip[0] = Math.max(clip[0], rect[0]);
          clip[1] = Math.max(clip[1], rect[1]);
          clip[2] = Math.min(clip[2], rect[2]);
          clip[3] = Math.min(clip[3], rect[3]);
          break;
        }
        case Op.TEXT: {
          const index = textIndex++;
          if (!(memory.u32(args + 32) >>> 24)) break;
          const font = memory.f32(args + 20);
          const alignment = memory.u32(args + 28);
          const x = memory.f32(args + 8) + (1 - alignment) * font * 0.3;
          const y = memory.f32(args + 12) - font * 0.3;
          const px = matrix[0] * x + matrix[2] * y + matrix[4];
          const py = matrix[1] * x + matrix[3] * y + matrix[5];
          if (!(px >= clip[0] && px < clip[2] && py >= clip[1] && py < clip[3])) break;
          const p = offset + memory.u32(args), size = memory.u32(args + 4);
          const old = previous?.[index];
          let unchanged = old?.bytes.length === size;
          for (let i = 0; unchanged && i < size; ++i) unchanged = old.bytes[i] === memory.bytes[p + i];
          let entry = old;
          if (!unchanged) {
            const bytes = memory.bytes.slice(p, p + size);
            entry = { bytes, value: decoder.decode(bytes) };
          }
          text[index] = entry;
          labels.push({ text: entry.value, x: px, y: py });
          break;
        }
      }
      offset = next;
    }
  }
}

// Read the latest native text draw operations for a browser tap target.
export function sceneLabels(module, scene) {
  const pointer = module._wa_sf_frame_acquire(scene);
  if (!pointer) return [];
  try {
    const packet = new FramePacket(new Memory(module)).read(pointer);
    let reader = readers.get(module);
    if (!reader) readers.set(module, reader = new SceneLabelReader());
    return reader.read(packet);
  } finally {
    module._wa_sf_frame_release(scene, pointer);
  }
}
