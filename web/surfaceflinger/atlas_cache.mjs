import { verbCoordinates } from './abi.mjs';

const ATLAS_SIZE = 2048;
const PAGE_LIMIT = 2;
export const aospRobotoFamily = 'AOSP Roboto';
export const aospRobotoFile = 'Roboto-Regular.ttf';
const aospRobotoURL = new URL(`../../build/fonts/${aospRobotoFile}`, import.meta.url);
const aospRobotoLoads = new WeakMap();
const sansSerif = `"${aospRobotoFamily}", Roboto, sans-serif`;
const families = [sansSerif, sansSerif, 'ui-monospace, "Noto Sans Mono CJK SC", monospace'];
const latinSample = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789';
const wideSample = '桌面搜索应用浏览设置相册立方体';
const ascii = Array.from({ length: 95 }, (_, i) => String.fromCharCode(i + 32));
const weightsPerFace = 9;
const advanceWords = 1 + ascii.length + 5;
const argbCSS = value => '#' + ((value << 8 | value >>> 24) >>> 0).toString(16).padStart(8, '0');

const embeddedFonts = new Map();
const fontPorts = new Set();
export let fontRevision = 0;
let nextFontFace = families.length;
let fontMeasure;
let textMaskContext;

// A browser FontFace takes one SFNT face. TTC table records use offsets
// relative to the collection, so copy the selected directory and its tables.
function openTypeFace(bytes, index) {
  const source = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  if (source.getUint32(0) !== 0x74746366) return index === 0 ? bytes : undefined;
  if (index >= source.getUint32(8)) return undefined;
  const start = source.getUint32(12 + 4 * index);
  const tableCount = source.getUint16(start + 4);
  const directorySize = 12 + 16 * tableCount;
  let size = directorySize;
  const tables = [];
  for (let i = 0; i < tableCount; ++i) {
    const record = 12 + 16 * i;
    const offset = source.getUint32(start + record + 8);
    const length = source.getUint32(start + record + 12);
    if (offset + length > bytes.length) return undefined;
    tables.push({ record, offset, length, dest: size });
    size += Math.ceil(length / 4) * 4;
    if (size > bytes.length) return undefined;
  }
  const face = new Uint8Array(size);
  const dest = new DataView(face.buffer);
  face.set(bytes.subarray(start, start + directorySize));
  let head;
  for (const { record, offset, length, dest: at } of tables) {
    face.set(bytes.subarray(offset, offset + length), at);
    dest.setUint32(record + 8, at);
    if (dest.getUint32(record) === 0x68656164 && length >= 12) {
      head = at;
      dest.setUint32(at + 8, 0);
    }
  }
  if (head !== undefined) {
    let checksum = 0;
    for (let i = 0; i < size; i += 4) checksum = (checksum + dest.getUint32(i)) >>> 0;
    dest.setUint32(head + 8, (0xb1b0afba - checksum) >>> 0);
  }
  return face;
}

function installFont(id, data, weight, italic) {
  const name = `Android Font ${id}`;
  const style = italic ? 'italic' : 'normal';
  const font = new FontFace(name, data, { weight: String(weight), style });
  void font.loaded.then(() => { ++fontRevision; }, () => {});
  if (font.status === 'error') return false;
  globalThis.fonts.add(font);
  embeddedFonts.set(id, { font, name, style, data, weight, italic });
  return true;
}

function sendFont(port, id, { data, weight, italic }) {
  const bytes = data.slice();
  port.postMessage({ id, bytes, weight, italic }, [bytes.buffer]);
}

export function shareSurfaceFonts(port) {
  for (const [id, entry] of embeddedFonts) sendFont(port, id, entry);
  fontPorts.add(port);
  return () => {
    fontPorts.delete(port);
    port.close();
  };
}

export function receiveSurfaceFonts(port) {
  port.onmessage = ({ data: { id, bytes, weight, italic } }) => {
    if (bytes) installFont(id, bytes, weight, italic);
    else globalThis.waSurfaceFonts.remove(id);
  };
}

globalThis.waSurfaceFonts = {
  add(bytes, index, weight, italic) {
    if (!globalThis.fonts || typeof FontFace !== 'function') return 0;
    try {
      const data = openTypeFace(bytes, index);
      if (!data) return 0;
      const id = nextFontFace++;
      if (!installFont(id, data, weight, italic)) return 0;
      for (const port of fontPorts) sendFont(port, id, embeddedFonts.get(id));
      return id;
    } catch {
      return 0;
    }
  },
  remove(id) {
    const entry = embeddedFonts.get(id);
    if (entry) {
      globalThis.fonts.delete(entry.font);
      embeddedFonts.delete(id);
      ++fontRevision;
      for (const port of fontPorts) port.postMessage({ id });
    }
  },
  measure(id, text, size, weight) {
    if (embeddedFonts.get(id)?.font.status !== 'loaded') return undefined;
    fontMeasure ??= canvas2D(1, 1).getContext('2d');
    fontMeasure.font = canvasFont(size, weight, id);
    return fontMeasure.measureText(text);
  },
  rasterize: rasterizeTextMask,
};

export async function loadAospRoboto(document) {
  const fonts = document?.fonts;
  const FontFace = document?.defaultView?.FontFace;
  if (!fonts || typeof FontFace !== 'function') return false;
  if (!aospRobotoLoads.has(fonts)) {
    const load = async () => {
      const face = new FontFace(aospRobotoFamily, `url("${aospRobotoURL.href}") format("truetype")`,
        { weight: '100 900' });
      fonts.add(await face.load());
      return true;
    };
    aospRobotoLoads.set(fonts, load().catch(() => false));
  }
  return aospRobotoLoads.get(fonts);
}

export function canvas2D(width, height) {
  if (typeof OffscreenCanvas !== 'undefined') return new OffscreenCanvas(width, height);
  return Object.assign(document.createElement('canvas'), { width, height });
}

export function canvasFont(px, weight, face, italic = false) {
  if (face >= families.length) {
    const embedded = embeddedFonts.get(face);
    if (embedded?.font.status === 'loaded')
      return `${italic ? 'italic' : embedded.style} ${weight || 400} ${px}px "${embedded.name}", ${sansSerif}`;
  }
  return `${italic ? 'italic ' : ''}${weight || 400} ${px}px ${families[face] ?? families[0]}`;
}

// Return a device-space glyph mask for synchronous Canvas(Bitmap) draws. JNI
// applies paint color, clipping and blending after reading the coverage.
function rasterizeTextMask(text, options) {
  const { size, weight, face, align, italic, rtl, style, stroke, letterSpacing, wordSpacing, matrix, clip } = options;
  if (typeof OffscreenCanvas === 'undefined' && typeof document === 'undefined') return undefined;
  const [a, c, tx, b, d, ty] = matrix;
  if (!matrix.every(Number.isFinite) || a * d === b * c) return {};
  try {
    textMaskContext ??= canvas2D(1, 1).getContext('2d', { willReadFrequently: true });
    const ctx = textMaskContext;
    if (!ctx) return undefined;
    const lineWidth = stroke > 0 ? stroke : 1 / Math.max(Math.hypot(a, b), Math.hypot(c, d));
    const configure = () => {
      ctx.font = canvasFont(size, weight, face, italic);
      ctx.textAlign = ['left', 'center', 'right'][align] ?? 'left';
      ctx.textBaseline = 'alphabetic';
      ctx.direction = rtl ? 'rtl' : 'ltr';
      ctx.letterSpacing = `${letterSpacing}px`;
      ctx.wordSpacing = `${wordSpacing}px`;
      ctx.lineWidth = lineWidth;
      ctx.miterLimit = 4;
    };
    configure();
    const metrics = ctx.measureText(text);
    const pad = style ? 2 * lineWidth : 0;
    const l = -metrics.actualBoundingBoxLeft - pad, r = metrics.actualBoundingBoxRight + pad;
    const t = -metrics.actualBoundingBoxAscent - pad, bot = metrics.actualBoundingBoxDescent + pad;
    const points = [[l, t], [l, bot], [r, t], [r, bot]];
    const xs = points.map(([x, y]) => a * x + c * y + tx);
    const ys = points.map(([x, y]) => b * x + d * y + ty);
    const left = Math.floor(Math.max(clip[0], Math.min(...xs) - 1));
    const top = Math.floor(Math.max(clip[1], Math.min(...ys) - 1));
    const right = Math.ceil(Math.min(clip[2], Math.max(...xs) + 1));
    const bottom = Math.ceil(Math.min(clip[3], Math.max(...ys) + 1));
    const width = right - left, height = bottom - top;
    if (!(width > 0 && height > 0)) return {};
    if (width > 4096 || height > 4096) return undefined;
    if (ctx.canvas.width !== width || ctx.canvas.height !== height) {
      ctx.canvas.width = width;
      ctx.canvas.height = height;
      configure();
    } else {
      ctx.resetTransform();
      ctx.clearRect(0, 0, width, height);
    }
    ctx.setTransform(a, b, c, d, tx - left, ty - top);
    if (style !== 1) ctx.fillText(text, 0, 0);
    if (style !== 0) ctx.strokeText(text, 0, 0);
    return { bounds: [left, top, right, bottom], data: ctx.getImageData(0, 0, width, height).data };
  } catch {
    return undefined;
  }
}

function hashRange(bytes, start, end, a, b, c, d, e, type) {
  // Include all parameters in the equality check below, including float fields.
  let hash = (type ^ a ^ Math.imul(b, 31) ^ Math.imul(c, 101) ^
    Math.imul(d * 64, 1009) ^ Math.imul(e * 64, 65537)) | 0;
  for (let p = start; p < end; ++p) hash = Math.imul(hash ^ bytes[p], 16777619);
  return hash;
}

class AtlasPage {
  constructor(backend) {
    this.canvas = canvas2D(ATLAS_SIZE, ATLAS_SIZE);
    this.ctx = this.canvas.getContext('2d');
    this.texture = backend.texture(ATLAS_SIZE, ATLAS_SIZE);
    this.free = [{ x: 0, y: 0, w: ATLAS_SIZE, h: ATLAS_SIZE }];
  }

  allocate(w, h) {
    let slot = -1, area = Infinity;
    for (let i = 0; i < this.free.length; ++i) {
      const r = this.free[i];
      if (r.w >= w && r.h >= h && r.w * r.h < area) {
        slot = i;
        area = r.w * r.h;
      }
    }
    if (slot === -1) return null;
    const [r] = this.free.splice(slot, 1);
    if (r.w > w) this.free.push({ x: r.x + w, y: r.y, w: r.w - w, h });
    if (r.h > h) this.free.push({ x: r.x, y: r.y + h, w: r.w, h: r.h - h });
    return { page: this, x: r.x, y: r.y, w, h };
  }

  release(slot) {
    const r = { x: slot.x, y: slot.y, w: slot.w, h: slot.h };
    for (let i = 0; i < this.free.length;) {
      const t = this.free[i];
      if (r.x === t.x && r.w === t.w && (r.y + r.h === t.y || t.y + t.h === r.y)) {
        r.y = Math.min(r.y, t.y);
        r.h += t.h;
      } else if (r.y === t.y && r.h === t.h && (r.x + r.w === t.x || t.x + t.w === r.x)) {
        r.x = Math.min(r.x, t.x);
        r.w += t.w;
      } else {
        ++i;
        continue;
      }
      this.free.splice(i, 1);
      i = 0;
    }
    this.free.push(r);
  }
}

export class AtlasCache {
  constructor(backend, metricsPointer = 0) {
    this.backend = backend;
    this.metricsPointer = metricsPointer;
    this.measure = canvas2D(1, 1).getContext('2d');
    this.pages = [];
    this.buckets = new Map();
    this.transient = [];
    this.calibrated = new Set();
    this.frame = 0;
    this.hits = 0;
    this.rasterizations = 0;
    this.uploads = 0;
  }

  beginFrame() {
    ++this.frame;
    for (const texture of this.transient) this.backend.destroyTexture(texture);
    this.transient.length = 0;
  }

  calibrate(memory, face, weight) {
    if (face >= families.length) return;
    const bucket = Math.max(1, Math.min(9, Math.round((weight || 400) / 100)));
    const id = face * weightsPerFace + bucket - 1;
    if (!this.metricsPointer || this.calibrated.has(id)) return;
    this.measure.font = canvasFont(64, bucket * 100, face);
    const latin = this.measure.measureText(latinSample);
    const wide = this.measure.measureText(wideSample);
    const { words } = memory;
    const at = this.metricsPointer / 4 + id * 5;
    const seq = Atomics.load(words, at);
    const scale = 65536 / 64;
    Atomics.store(words, at, seq | 1);
    Atomics.store(words, at + 1, Math.ceil(latin.width * scale / latinSample.length));
    Atomics.store(words, at + 2, Math.ceil(wide.width * scale / wideSample.length));
    Atomics.store(words, at + 3, Math.round((latin.fontBoundingBoxAscent || 51.2) * scale));
    Atomics.store(words, at + 4, Math.round((latin.fontBoundingBoxDescent || 12.8) * scale));
    Atomics.store(words, at, (((seq & ~1) + 2) >>> 0) || 2);
    if (this.advancesPointer) this.calibrateAdvances(words, id, face, bucket * 100);
    this.calibrated.add(id);
  }

  calibrateAdvances(words, id, face, weight) {
    const advances = new Uint32Array(ascii.length);
    let wide = 0;
    this.measure.textAlign = 'left';
    this.measure.textBaseline = 'alphabetic';
    // System UI fonts can select different optical sizes for labels and titles.
    // Measure both ranges and leave room for positive pair kerning.
    for (const size of [13, 20, 32, 64]) {
      this.measure.font = canvasFont(size, weight, face);
      const scale = 65536 / size;
      const extent = char => {
        const metrics = this.measure.measureText(char);
        return Math.ceil(Math.max(metrics.width, metrics.actualBoundingBoxRight || 0) * scale);
      };
      for (let i = 0; i < ascii.length; ++i) advances[i] = Math.max(advances[i], extent(ascii[i]));
      for (const char of wideSample) wide = Math.max(wide, extent(char));
    }
    const upper = Math.max(...advances.subarray(65 - 32, 91 - 32));
    const lower = Math.max(...advances.subarray(97 - 32, 123 - 32));
    const digit = Math.max(...advances.subarray(48 - 32, 58 - 32));
    const punct = Math.max(...advances.subarray(0, 48 - 32), ...advances.subarray(58 - 32, 65 - 32),
      ...advances.subarray(91 - 32, 97 - 32), ...advances.subarray(123 - 32));
    const at = this.advancesPointer / 4 + id * advanceWords;
    const seq = Atomics.load(words, at);
    const kerningAllowance = 1024;
    Atomics.store(words, at, seq | 1);
    for (let i = 0; i < ascii.length; ++i) Atomics.store(words, at + 1 + i, advances[i] + kerningAllowance);
    for (const [i, value] of [upper, lower, digit, punct, wide || 65536].entries()) {
      Atomics.store(words, at + 1 + ascii.length + i, value + kerningAllowance);
    }
    Atomics.store(words, at, (((seq & ~1) + 2) >>> 0) || 2);
  }

  calibrateFonts(memory, scene) {
    this.advancesPointer = memory.module._wa_sf_font_advances?.(scene) >>> 0;
    // The final row signals to the guest that it can remeasure with this set.
    for (let face = 0; face < families.length; ++face) {
      for (let weight = 100; weight <= 900; weight += 100) this.calibrate(memory, face, weight);
    }
  }

  lookup(m, start, end, type, a, b, c, d, e) {
    const hash = hashRange(m.bytes, start, end, a, b, c, d, e, type);
    const bucket = this.buckets.get(hash);
    if (bucket) {
      outer: for (const entry of bucket) {
        if (entry.type !== type || entry.a !== a || entry.b !== b || entry.c !== c ||
            entry.d !== d || entry.e !== e || entry.key.length !== end - start) continue;
        for (let i = 0; i < entry.key.length; ++i) {
          if (m.bytes[start + i] !== entry.key[i]) continue outer;
        }
        entry.frame = this.frame;
        ++this.hits;
        return entry;
      }
    }
    return null;
  }

  store(m, start, end, type, a, b, c, d, e, slot, left, top, advance, scale) {
    const page = slot.page;
    const texture = page?.texture ?? slot.texture;
    const entry = {
      type, a, b, c, d, e, frame: this.frame, slot, texture,
      left, top, advance, width: slot.w / scale, height: slot.h / scale,
      u: slot.x / texture.width, v: slot.y / texture.height,
      du: slot.w / texture.width, dv: slot.h / texture.height,
    };
    if (page) {
      const hash = hashRange(m.bytes, start, end, a, b, c, d, e, type);
      entry.key = m.bytes.slice(start, end);
      let bucket = this.buckets.get(hash);
      if (!bucket) this.buckets.set(hash, bucket = []);
      bucket.push(entry);
    }
    const x = slot.x, y = slot.y;
    this.backend.uploadSource(texture, page?.canvas ?? slot.canvas, x, y, slot.w, slot.h, x, y);
    ++this.uploads;
    ++this.rasterizations;
    return entry;
  }

  allocate(w, h) {
    if (w > this.backend.maxTextureSize || h > this.backend.maxTextureSize) return null;
    if (w <= ATLAS_SIZE && h <= ATLAS_SIZE) {
      for (;;) {
        for (const page of this.pages) {
          const slot = page.allocate(w, h);
          if (slot) return slot;
        }
        if (this.pages.length < PAGE_LIMIT) {
          const page = new AtlasPage(this.backend);
          this.pages.push(page);
          return page.allocate(w, h);
        }
        let oldest, oldestHash, oldestBucket;
        for (const [hash, bucket] of this.buckets) {
          for (const entry of bucket) {
            if (entry.frame < (oldest?.frame ?? this.frame)) {
              oldest = entry;
              oldestHash = hash;
              oldestBucket = bucket;
            }
          }
        }
        if (!oldest) break; // live quads cannot lose their atlas pixels mid-frame
        oldest.slot.page.release(oldest.slot);
        oldestBucket.splice(oldestBucket.indexOf(oldest), 1);
        if (!oldestBucket.length) this.buckets.delete(oldestHash);
      }
    }
    const canvas = canvas2D(w, h), texture = this.backend.texture(w, h);
    this.transient.push(texture);
    return { canvas, texture, x: 0, y: 0, w, h };
  }

  context(slot, scale, x, y) {
    const { x: sx, y: sy, w, h } = slot;
    const ctx = slot.page?.ctx ?? slot.canvas.getContext('2d');
    ctx.setTransform(1, 0, 0, 1, 0, 0);
    ctx.clearRect(sx, sy, w, h);
    ctx.save();
    ctx.beginPath();
    ctx.rect(sx, sy, w, h);
    ctx.clip();
    ctx.setTransform(scale, 0, 0, scale, sx - x * scale, sy - y * scale);
    return ctx;
  }

  text(m, p, len, size, weight, color, face, scale) {
    if (!len) return null;
    if (face >= families.length && embeddedFonts.get(face)?.font.status !== 'loaded') face = 0;
    const end = p + len;
    const hit = this.lookup(m, p, end, 1, color, weight, face, size, scale);
    if (hit) return hit;
    const str = m.utf8(p, len);
    const spec = canvasFont(size, weight, face);
    this.measure.font = spec;
    this.measure.textAlign = 'left';
    this.measure.textBaseline = 'alphabetic';
    const metrics = this.measure.measureText(str);
    const margin = 2 / scale;
    const left = -Math.max(0, metrics.actualBoundingBoxLeft ?? 0) - margin;
    const top = -(metrics.actualBoundingBoxAscent ?? size) - margin;
    const right = Math.max(metrics.width, metrics.actualBoundingBoxRight ?? 0) + margin;
    const bottom = (metrics.actualBoundingBoxDescent ?? size * 0.25) + margin;
    const slot = this.allocate(Math.ceil((right - left) * scale), Math.ceil((bottom - top) * scale));
    if (!slot) return null;
    const ctx = this.context(slot, scale, left, top);
    ctx.font = spec;
    ctx.textAlign = 'left';
    ctx.textBaseline = 'alphabetic';
    ctx.fillStyle = argbCSS(color);
    ctx.fillText(str, 0, 0);
    ctx.restore();
    const entry = this.store(m, p, end, 1, color, weight, face, size, scale, slot, left, top, metrics.width, scale);
    entry.text = str;
    return entry;
  }

  path(m, start, end, color, style, strokeWidth, fillRule, scale) {
    const hit = this.lookup(m, start, end, 2, color, style, fillRule, strokeWidth, scale);
    if (hit) return hit;
    const path = new Path2D();
    let l = Infinity, t = Infinity, r = -Infinity, b = -Infinity;
    for (let p = start; p < end;) {
      const verb = m.u32(p);
      const coords = verbCoordinates[verb];
      p += 4;
      for (let i = 0; i < coords; i += 2) {
        const x = m.f32(p + i * 4), y = m.f32(p + i * 4 + 4);
        l = Math.min(l, x);
        r = Math.max(r, x);
        t = Math.min(t, y);
        b = Math.max(b, y);
      }
      switch (verb) {
        case 1: path.moveTo(m.f32(p), m.f32(p + 4)); break;
        case 2: path.lineTo(m.f32(p), m.f32(p + 4)); break;
        case 3: path.quadraticCurveTo(m.f32(p), m.f32(p + 4), m.f32(p + 8), m.f32(p + 12)); break;
        case 4: path.bezierCurveTo(m.f32(p), m.f32(p + 4), m.f32(p + 8), m.f32(p + 12),
          m.f32(p + 16), m.f32(p + 20)); break;
        case 5: path.closePath(); break;
      }
      p += coords * 4;
    }
    const lineWidth = strokeWidth || 1 / scale;
    const pad = 2 / scale + (style ? 2 * lineWidth : 0);
    const left = l - pad, top = t - pad;
    const slot = this.allocate(Math.ceil((r - l + 2 * pad) * scale), Math.ceil((b - t + 2 * pad) * scale));
    if (!slot) return null;
    const ctx = this.context(slot, scale, left, top);
    if (style) {
      ctx.strokeStyle = argbCSS(color);
      ctx.lineWidth = lineWidth;
      ctx.miterLimit = 4;
      ctx.stroke(path);
    } else {
      ctx.fillStyle = argbCSS(color);
      ctx.fill(path, fillRule ? 'evenodd' : 'nonzero');
    }
    ctx.restore();
    return this.store(m, start, end, 2, color, style, fillRule, strokeWidth, scale, slot, left, top, 0, scale);
  }

  dispose() {
    this.beginFrame();
    for (const page of this.pages) this.backend.destroyTexture(page.texture);
    this.pages.length = 0;
    this.buckets.clear();
  }
}
