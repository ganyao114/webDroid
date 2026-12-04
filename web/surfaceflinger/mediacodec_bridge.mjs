import { Codec, CodecAction, CodecFlag, CodecStatus, CODEC_AU_SIZE, CODEC_REQUEST_CAPACITY, Ring } from './abi.mjs';
const defaultCodecs = ['', 'avc1.42001f', 'vp09.00.10.08', 'av01.0.04M.08', 'hvc1.1.6.L93.B0'];

function annexBUnits(bytes) {
  if (bytes[0] !== 0 || bytes[1] !== 0) return [];
  let first = 2;
  while (bytes[first] === 0) ++first;
  if (bytes[first] !== 1) return [];

  const units = [];
  let start = first + 1;
  for (let one = bytes.indexOf(1, start); one !== -1; one = bytes.indexOf(1, one + 1)) {
    if (one - start < 2 || bytes[one - 1] || bytes[one - 2]) continue;
    let end = one - 2;
    while (end > start && bytes[end - 1] === 0) --end;
    if (end > start) units.push(bytes.subarray(start, end));
    start = one + 1;
  }
  let end = bytes.length;
  while (end > start && bytes[end - 1] === 0) --end;
  if (end > start) units.push(bytes.subarray(start, end));
  return units;
}

function lengthPrefixedUnits(bytes, prefix, kind) {
  const units = [];
  for (let i = 0; i < bytes.length;) {
    if (i + prefix > bytes.length) return [];
    let length = 0;
    for (let j = 0; j < prefix; ++j) length = length * 256 + bytes[i++];
    if (!length || i + length > bytes.length || bytes[i] & 0x80 ||
        (kind === Codec.HEVC ? length < 2 || !(bytes[i + 1] & 7) : !(bytes[i] & 31))) return [];
    units.push(bytes.subarray(i, i + length));
    i += length;
  }
  return units;
}

function writeUnits(units, prefix = 0) {
  const size = prefix || 4;
  const data = new Uint8Array(units.reduce((sum, unit) => sum + size + unit.length, 0));
  let pos = 0;
  for (const unit of units) {
    if (prefix && unit.length >= 256 ** prefix) throw new Error('Video NAL exceeds its length field');
    let length = prefix ? unit.length : 1;
    for (let i = size - 1; i >= 0; --i) {
      data[pos + i] = length;
      length >>>= 8;
    }
    data.set(unit, pos + size);
    pos += size + unit.length;
  }
  return data;
}

function nalType(kind, unit) {
  return kind === Codec.AVC ? unit[0] & 31 : (unit[0] >>> 1) & 63;
}

function hex(bytes) {
  return Array.from(bytes, value => value.toString(16).padStart(2, '0'));
}

function hevcCodec(profile) {
  if (!(profile?.length >= 12)) return defaultCodecs[Codec.HEVC];
  const space = ['', 'A', 'B', 'C'][profile[0] >>> 6];
  const tier = profile[0] & 32 ? 'H' : 'L';
  let compatibility = 0;
  for (let i = 0; i < 32; ++i) {
    compatibility = (compatibility << 1) | ((profile[4 - (i >>> 3)] >>> (i & 7)) & 1);
  }
  let end = 11;
  while (end > 5 && profile[end - 1] === 0) --end;
  return ['hvc1', space + (profile[0] & 31), (compatibility >>> 0).toString(16),
    tier + profile[11], ...hex(profile.subarray(5, end))].join('.');
}

function hevcProfile(sps) {
  if (!sps) return undefined;
  const rbsp = [];
  let zeros = 0;
  for (let i = 2; i < sps.length && rbsp.length < 13; ++i) {
    const byte = sps[i];
    if (byte === 3 && zeros >= 2) {
      zeros = 0;
      continue;
    }
    rbsp.push(byte);
    zeros = byte ? 0 : zeros + 1;
  }
  return Uint8Array.from(rbsp.slice(1));
}

function decoderBitstream(kind, flags, bytes) {
  const record = flags & (CodecFlag.AVCC | CodecFlag.HVCC);
  const parameterSets = flags & CodecFlag.PARAMETER_SETS ? annexBUnits(bytes) : [];
  const sps = parameterSets.find(unit => nalType(kind, unit) === (kind === Codec.AVC ? 7 : 33));
  let codec = defaultCodecs[kind], prefix = 0;
  if (kind === Codec.AVC) {
    const header = record ? bytes : sps;
    if (header?.length >= 4) codec = 'avc1.' + hex(header.subarray(1, 4)).join('');
    if (record) prefix = ((bytes[4] ?? 3) & 3) + 1;
  } else if (kind === Codec.HEVC) {
    codec = hevcCodec(record ? bytes.subarray(1, 13) : hevcProfile(sps));
    if (record) prefix = ((bytes[21] ?? 3) & 3) + 1;
  }
  return { kind, codec, prefix, parameterSets, description: record || kind === Codec.VP9 || kind === Codec.AV1
    ? bytes : undefined };
}

function inBandBitstream(kind, bytes) {
  const spsType = kind === Codec.AVC ? 7 : 33;
  const hasSps = units => units.some(unit => nalType(kind, unit) === spsType);
  let units = annexBUnits(bytes);
  let inputPrefix = 0;
  if (!hasSps(units)) {
    for (const prefix of [4, 2, 1]) {
      const lengthUnits = lengthPrefixedUnits(bytes, prefix, kind);
      if (!hasSps(lengthUnits)) continue;
      units = lengthUnits;
      inputPrefix = prefix;
      break;
    }
  }
  const parameterSets = units.filter(unit => {
    const type = nalType(kind, unit);
    return kind === Codec.AVC ? type === 7 || type === 8 : type >= 32 && type <= 34;
  });
  return { ...decoderBitstream(kind, CodecFlag.PARAMETER_SETS, writeUnits(parameterSets)), inputPrefix };
}

const lengthPrefixes = [4, 2, 1];

function normalizeAccessUnit(stream, bytes, key) {
  const { kind, prefix, inputPrefix = prefix, parameterSets } = stream;
  if (kind !== Codec.AVC && kind !== Codec.HEVC) return { bytes, key };
  // Parse the configured format first. A valid four-byte NAL length can
  // share its prefix with a three-byte Annex B start code.
  const lengthUnits = inputPrefix ? lengthPrefixedUnits(bytes, inputPrefix, kind) : [];
  const annex = lengthUnits.length ? [] : annexBUnits(bytes);
  let units = lengthUnits.length ? lengthUnits : annex;
  if (!units.length) {
    for (const size of lengthPrefixes) {
      if (size !== inputPrefix && (units = lengthPrefixedUnits(bytes, size, kind)).length) break;
    }
    if (!units.length) units = [bytes];
  }
  key ||= units.some(unit => {
    const type = nalType(kind, unit);
    return kind === Codec.AVC ? type === 5 : type >= 16 && type <= 23;
  });
  if (prefix) return { bytes: lengthUnits.length ? bytes : writeUnits(units, prefix), key };
  if (key && parameterSets.length) {
    const types = units.map(unit => nalType(kind, unit));
    const missing = parameterSets.filter(unit => !types.includes(nalType(kind, unit)));
    if (missing.length) return { bytes: writeUnits([...missing, ...units]), key };
  }
  return { bytes: annex.length ? bytes : writeUnits(units), key };
}

const guestOutputBuffers = 12; // MediaCodecs::OutputBufferCount
const decoderQueueCapacity = 8;
const maxPresentationLateness = 100;
const maxCadenceAdjustment = 35;

export class MediaCodecBridge {
  constructor(memory, requests, events, platform = globalThis, { compositorVsync = false } = {}) {
    this.memory = memory;
    if (typeof requests === 'function') this.requestPointer = requests;
    else this.requests = new Ring(memory, requests, CODEC_REQUEST_CAPACITY, 88 + CODEC_AU_SIZE);
    this.events = new Ring(memory, events, 64, 32);
    // Include pending outputs, guest leases, and in-flight access units.
    this.outputCapacity = 2 * guestOutputBuffers + 2 * CODEC_REQUEST_CAPACITY + decoderQueueCapacity;
    this.platform = platform;
    this.clock = platform.performance ?? performance;
    this.compositorVsync = compositorVsync;
    this.decoders = new Map();
    this.inBandConfigs = new Map();
    this.telemetry = { configured: 0, decoded: 0, presented: 0, unsupported: 0, errors: 0 };
    this.notifications = [];
    this.serial = 0;
    this.lastFrameAt = -Infinity;
    this.lastVsyncTime = -Infinity;
    this.presentationCanceled = 0;
    this.presentationDrops = 0;
    this.closed = false;
    this.pending = new Set();
    this.completedRequests = new Set();
  }

  static async probe(codec, width = 320, height = 180, platform = globalThis) {
    if (!platform.VideoDecoder) return 'unavailable';
    try {
      const result = await platform.VideoDecoder.isConfigSupported({
        codec: defaultCodecs[codec] ?? codec, codedWidth: width, codedHeight: height,
        hardwareAcceleration: 'prefer-hardware',
      });
      return result.supported ? 'supported' : 'unsupported';
    } catch {
      return 'unsupported';
    }
  }

  report(id, status, timestamp = 0, width = 0, height = 0, detail = 0) {
    this.notifications.push({ id, status, timestamp, width, height, detail });
    this.publishEvents();
  }

  publishEvents() {
    let published = false;
    while (this.notifications.length) {
      const slot = this.events.reserve(1, false);
      if (slot === -1) break;
      const p = this.events.offset(slot);
      const { view } = this.memory;
      const { id, status, timestamp, width, height, detail } = this.notifications.shift();
      view.setUint32(p, id, true);
      view.setUint32(p + 4, status, true);
      view.setUint32(p + 8, width, true);
      view.setUint32(p + 12, height, true);
      view.setBigInt64(p + 16, BigInt(timestamp), true);
      view.setUint32(p + 24, detail, true);
      view.setUint32(p + 28, 0, true);
      this.events.publish();
      published = true;
    }
    if (published) this.onProgress?.();
  }

  closeDecoder(id) {
    this.inBandConfigs.delete(id);
    const entry = this.decoders.get(id);
    if (!entry) return;
    this.decoders.delete(id);
    if (entry.decoder.state !== 'closed') entry.decoder.close();
    if (entry.frame) {
      entry.frame.close();
      ++this.serial;
    }
    for (const frame of entry.outputs.values()) frame.close();
    for (const { frame } of entry.scheduled) frame.close();
    this.presentationCanceled += entry.scheduled.length;
  }

  discardOldestPresentation(entry) {
    const oldest = entry.scheduled.shift();
    if (!oldest) return false;
    oldest.frame.close();
    ++this.presentationDrops;
    return true;
  }

  discardStalePresentations(entry, now) {
    // Keep at least one due frame for the next draw.
    while (entry.scheduled[1]?.time < now - maxPresentationLateness) this.discardOldestPresentation(entry);
  }

  scheduleFrame(entry, frame, delayMs = 0) {
    const queue = entry.scheduled;
    const now = this.clock.now();
    // Decoding can continue while the compositor is waiting for its next vsync.
    this.discardStalePresentations(entry, now);
    const time = now + delayMs;
    if (queue.length >= this.outputCapacity) this.discardOldestPresentation(entry);
    let index = queue.length;
    while (index > 0 && queue[index - 1].time > time) --index;
    queue.splice(index, 0, { time, frame, timed: delayMs > 0 });
    // Preserve the number of outputs released for display, including a release followed by a close.
    ++this.telemetry.presented;
  }

  // Only the compositor selects a new frame, immediately before drawing the scene.
  advancePresentation(vsyncTime = this.clock.now()) {
    if (vsyncTime <= this.lastVsyncTime) return;
    this.lastVsyncTime = vsyncTime;
    const now = this.clock.now();
    for (const entry of this.decoders.values()) {
      const queue = entry.scheduled;
      if (!(queue[0]?.time <= now)) continue;
      this.discardStalePresentations(entry, now);
      const { frame, time, timed } = queue[0];
      const spacing = (frame.timestamp - entry.frame?.timestamp) / 1000;
      const target = entry.presentationTime + spacing;
      // Keep media time across vsyncs to absorb short bursts, including fractional refresh intervals.
      // Explicit release times and discontinuities start a new clock.
      const paced = !timed && spacing > 0 && spacing <= maxPresentationLateness &&
        Math.abs(target - time) <= maxCadenceAdjustment;
      if (paced && target > vsyncTime + 1) continue;
      this.selectFrame(entry, queue.shift().frame, now);
      entry.presentationTime = paced ? target : vsyncTime;
    }
  }

  selectFrame(entry, frame, now) {
    entry.frame?.close();
    entry.frame = frame;
    entry.generation = ++this.serial;
    this.lastFrameAt = now;
  }

  releaseOutput(entry, token, render, delayMs) {
    const frame = entry.outputs.get(token);
    if (!frame) return;
    entry.outputs.delete(token);
    if (render) this.scheduleFrame(entry, frame, delayMs);
    else frame.close();
  }

  fail(id, detail) {
    this.closeDecoder(id);
    ++this.telemetry.errors;
    this.report(id, CodecStatus.ERROR, 0, 0, 0, detail);
  }

  async configure(id, config, stream, managed) {
    this.closeDecoder(id);
    const { VideoDecoder } = this.platform;
    let support;
    try {
      support = await VideoDecoder?.isConfigSupported(config);
    } catch {
      support = null;
    }
    if (this.closed) return;
    if (!support?.supported) {
      ++this.telemetry.unsupported;
      this.report(id, CodecStatus.UNSUPPORTED);
      return;
    }
    const entry = {
      decoder: null, frame: null, generation: 0, token: 0, outputs: new Map(), scheduled: [], stream,
    };
    try {
      entry.decoder = new VideoDecoder({
        output: frame => {
          if (this.decoders.get(id) !== entry) {
            frame.close();
            return;
          }
          // Released frames can make room for a new lease even if vsync is paused.
          if (managed && entry.outputs.size + entry.scheduled.length >= this.outputCapacity &&
              !this.discardOldestPresentation(entry)) {
            frame.close();
            this.fail(id, 5);
            return;
          }
          const token = managed ? ++entry.token : 0;
          if (managed) entry.outputs.set(token, frame);
          else this.scheduleFrame(entry, frame);
          ++this.telemetry.decoded;
          this.report(id, CodecStatus.DECODED, frame.timestamp, frame.displayWidth, frame.displayHeight, token);
        },
        error: () => {
          if (this.decoders.get(id) !== entry) return;
          this.fail(id, 1);
        },
      });
      entry.decoder.ondequeue = () => {
        if (!entry.awaitingDequeue || this.decoders.get(id) !== entry) return;
        entry.awaitingDequeue = false;
        this.pump();
      };
      entry.decoder.configure(support.config);
      this.decoders.set(id, entry);
      ++this.telemetry.configured;
      this.report(id, CodecStatus.CONFIGURED, 0, config.codedWidth, config.codedHeight);
    } catch {
      if (entry.decoder && entry.decoder.state !== 'closed') entry.decoder.close();
      ++this.telemetry.errors;
      this.report(id, CodecStatus.ERROR, 0, 0, 0, 2);
    }
  }

  startConfiguration(id, config, stream, managed) {
    this.pending.add(id);
    void this.configure(id, config, stream, managed).finally(() => this.resumeRequests(id));
  }

  flush(id, entry, status, timestamp = 0) {
    const result = entry.decoder.flush();
    this.pending.add(id);
    void result.then(
      () => { if (this.decoders.get(id) === entry) this.report(id, status, timestamp); },
      () => { if (this.decoders.get(id) === entry) this.fail(id, 3); },
    ).finally(() => this.resumeRequests(id));
  }

  resumeRequests(id) {
    this.pending.delete(id);
    if (this.compositorVsync) this.pump();
  }

  get playing() { return this.decoders.size > 0 && this.clock.now() - this.lastFrameAt < 1000; }

  terminalControl(id, index, end) {
    for (let i = (index + 1) >>> 0; i !== end; i = (i + 1) >>> 0) {
      if (this.completedRequests.has(i)) continue;
      const p = this.requests.offset(i);
      if (this.memory.u32(p + 4) !== id) continue;
      const action = this.memory.u32(p);
      if (action === CodecAction.CLOSE || action === CodecAction.FLUSH || action === CodecAction.CONFIGURE)
        return action;
      if (action === CodecAction.AU && (this.memory.u32(p + 12) & CodecFlag.EOS)) return CodecAction.FLUSH;
    }
  }

  // Keep blocked input in its Wasm slot. The shared read cursor can only move
  // over completed slots, even when releases or another decoder pass that input.
  pump() {
    if (this.closed) return;
    if (!this.requests) {
      const pointer = this.requestPointer();
      if (!pointer) return;
      this.requests = new Ring(this.memory, pointer, CODEC_REQUEST_CAPACITY, 88 + CODEC_AU_SIZE);
      this.requestPointer = undefined;
    }
    this.publishEvents();
    const { requests, completedRequests, memory: m } = this;
    const start = requests.readIndex, end = requests.writeIndex;
    let read = start;
    let blocked, barriers, terminal;
    for (let index = start; index !== end; index = (index + 1) >>> 0) {
      if (completedRequests.has(index)) {
        if (index === read) {
          completedRequests.delete(index);
          read = (read + 1) >>> 0;
        }
        continue;
      }
      const p = requests.offset(index);
      const action = m.u32(p), id = m.u32(p + 4);
      const entry = this.decoders.get(id);
      let handled = false;
      if (action === CodecAction.RELEASE_OUTPUT && !barriers?.has(id)) {
        handled = this.handleRequest(p, action, id, entry);
      } else if (!blocked?.has(id) && !this.pending.has(id) &&
          (!this.notifications.length || action === CodecAction.CLOSE)) {
        const full = action === CodecAction.AU && entry?.decoder.decodeQueueSize >= decoderQueueCapacity;
        if (full && m.u32(p + 24)) {
          terminal ??= new Map();
          if (!terminal.has(id)) {
            const control = m.u32(p + 12) & CodecFlag.EOS ? CodecAction.FLUSH : this.terminalControl(id, index, end);
            terminal.set(id, control);
          }
          const control = terminal.get(id);
          if (control === CodecAction.CLOSE) {
            // A close releases the decoder and cancels input it hasn't accepted.
            handled = true;
          } else if (control === CodecAction.FLUSH &&
              entry.decoder.decodeQueueSize < decoderQueueCapacity + CODEC_REQUEST_CAPACITY) {
            // Submit the bounded set of preceding slots before the flush fence.
            handled = this.handleRequest(p, action, id, entry);
          } else {
            entry.awaitingDequeue = true;
          }
        } else {
          handled = this.handleRequest(p, action, id, entry);
        }
      }
      if (handled) {
        if (index === read) read = (read + 1) >>> 0;
        else completedRequests.add(index);
      } else {
        (blocked ??= new Set()).add(id);
        if (action === CodecAction.CONFIGURE || action === CodecAction.CLOSE) (barriers ??= new Set()).add(id);
      }
    }
    if (read !== start) {
      requests.consume((read - start) >>> 0);
      if (((end - start) >>> 0) === requests.capacity) this.onProgress?.();
    }
    if (!this.compositorVsync) {
      // Standalone polling clients read the newest available frame without a compositor.
      const now = this.clock.now();
      for (const entry of this.decoders.values()) {
        while (entry.scheduled[0]?.time <= now) this.selectFrame(entry, entry.scheduled.shift().frame, now);
      }
    }
  }

  handleRequest(p, action, id, entry) {
    const m = this.memory, flags = m.u32(p + 12);
    try {
      switch (action) {
        case CodecAction.CONFIGURE: {
          let nameLen = 0;
          while (nameLen < 48 && m.bytes[p + 40 + nameLen]) ++nameLen;
          const len = m.u32(p + 24);
          if (len > CODEC_AU_SIZE) throw new Error('Video configuration exceeds the ring slot');
          const stream = decoderBitstream(m.u32(p + 8), flags, m.bytes.slice(p + 88, p + 88 + len));
          const config = {
            codec: nameLen ? m.utf8(p + 40, nameLen) : stream.codec,
            codedWidth: m.u32(p + 16), codedHeight: m.u32(p + 20), optimizeForLatency: true,
            hardwareAcceleration: 'prefer-hardware',
          };
          if (stream.description?.length) config.description = stream.description;
          const managed = !!(flags & CodecFlag.MANAGED_OUTPUT);
          if (managed && !nameLen && !len && (stream.kind === Codec.AVC || stream.kind === Codec.HEVC)) {
            // A decoder may get its first SPS in-band. Derive the profile
            // before asking WebCodecs to choose a platform decoder.
            this.closeDecoder(id);
            this.inBandConfigs.set(id, { kind: stream.kind, config });
          } else {
            this.startConfiguration(id, config, stream, managed);
          }
          break;
        }
        case CodecAction.AU: {
          const size = m.u32(p + 24);
          if (size > CODEC_AU_SIZE) throw new Error('Video access unit exceeds the ring slot');
          const inBand = this.inBandConfigs.get(id);
          if (inBand) {
            const stream = inBandBitstream(inBand.kind, m.bytes.subarray(p + 88, p + 88 + size));
            this.startConfiguration(id, { ...inBand.config, codec: stream.codec }, stream, true);
            return false; // Submit this access unit after the decoder is configured.
          }
          if (!entry) break; // configure has already reported its fallback status
          const duration = m.u32(p + 28), timestamp = Number(m.i64(p + 32));
          if (size) {
            // EncodedVideoChunk copies the data synchronously before the ring slot is released.
            const data = m.bytes.subarray(p + 88, p + 88 + size);
            const key = !!(flags & CodecFlag.KEY);
            const au = normalizeAccessUnit(entry.stream, data, key);
            entry.decoder.decode(new this.platform.EncodedVideoChunk({
              type: au.key ? 'key' : 'delta', timestamp, ...(duration ? { duration } : {}), data: au.bytes,
            }));
          }
          if (flags & CodecFlag.EOS) this.flush(id, entry, CodecStatus.EOS, timestamp);
          break;
        }
        case CodecAction.FLUSH:
          if (entry) this.flush(id, entry, CodecStatus.FLUSHED);
          break;
        case CodecAction.RELEASE_OUTPUT:
          if (entry) this.releaseOutput(entry, m.u32(p + 28), flags & CodecFlag.RENDER,
            Number(m.i64(p + 32)) / 1000);
          break;
        case CodecAction.CLOSE:
          this.closeDecoder(id);
          this.report(id, CodecStatus.CLOSED);
          break;
      }
    } catch {
      this.fail(id, 4);
    }
    return true;
  }

  latest(id) { return this.decoders.get(id); }

  dispose() {
    this.closed = true;
    for (const id of this.decoders.keys()) this.closeDecoder(id);
    this.inBandConfigs.clear();
    this.pending.clear();
    this.completedRequests.clear();
    this.notifications.length = 0;
  }
}

const workletUrl = new URL('../gfx/audio_worklet.js', import.meta.url);
const sampleRate = 3;
const writePosition = 4;
const readPosition = 5;
const underrunFrames = 6;
const readerIdle = 0, readerBusy = 1, readerAudible = 2;
const mutedIntervalMs = 10;

export async function connectPcmRing(context, buffer, byteOffset, reader) {
  await context.audioWorklet.addModule(workletUrl);
  const node = new AudioWorkletNode(context, 'wa-pcm-ring', {
    numberOfInputs: 0, numberOfOutputs: 1, outputChannelCount: [2],
    processorOptions: { buffer, byteOffset, reader },
  });
  node.connect(context.destination);
  return node;
}

export class PcmAudioOutput {
  #context;
  #node;
  #header;
  #start;
  #reader;
  #mutedTimer;
  #mutedTime;
  #frameFraction = 0;
  #connecting;
  #closed = false;
  #error;

  constructor(module, offset = module._wa_guest_audio_ring?.() >>> 0) {
    const buffer = module.wasmMemory?.buffer;
    if (offset && typeof SharedArrayBuffer !== 'undefined' && buffer instanceof SharedArrayBuffer) {
      this.buffer = buffer;
      this.offset = offset;
      this.#header = new Uint32Array(buffer, offset, 8);
      this.#start = Atomics.load(this.#header, readPosition);
      this.#reader = new Int32Array(new SharedArrayBuffer(Int32Array.BYTES_PER_ELEMENT));
      this.#startMutedDrain();
    }
  }

  #startMutedDrain() {
    if (this.#closed || this.#mutedTimer !== undefined) return;
    this.#mutedTime = performance.now();
    this.#frameFraction = 0;
    this.#mutedTimer = setInterval(() => this.#drainMuted(), mutedIntervalMs);
  }

  #stopMutedDrain() {
    clearInterval(this.#mutedTimer);
    this.#mutedTimer = undefined;
  }

  #drainMuted() {
    const now = performance.now();
    const frames = (now - this.#mutedTime) * Atomics.load(this.#header, sampleRate) / 1000 + this.#frameFraction;
    this.#mutedTime = now;
    const budget = Math.floor(frames);
    this.#frameFraction = frames - budget;

    const owner = Atomics.load(this.#reader, 0);
    if (owner === readerAudible && this.#node && this.#context.state === 'running') {
      this.#stopMutedDrain();
      return;
    }
    // The worklet may start processing before the context reports its new state.
    if (owner === readerBusy || Atomics.compareExchange(this.#reader, 0, owner, readerBusy) !== owner) return;
    const start = Atomics.load(this.#header, readPosition);
    const end = Atomics.load(this.#header, writePosition);
    const count = Math.min((end - start) >>> 0, budget);
    if (count) Atomics.store(this.#header, readPosition, start + count);
    Atomics.store(this.#reader, 0, readerIdle);
  }

  unlock() {
    if (this.#closed || !this.#header || typeof AudioContext !== 'function') return;
    try {
      if (!this.#context) {
        this.#context = new AudioContext({ sampleRate: Atomics.load(this.#header, sampleRate) });
        this.#context.addEventListener('statechange', () => {
          if (this.#context.state !== 'running') this.#startMutedDrain();
        });
      }
      const context = this.#context;
      if (context.state !== 'running') {
        void context.resume().catch(error => { if (!this.#closed) this.#error = error.message; });
      }
      this.#connecting ??= connectPcmRing(context, this.buffer, this.offset, this.#reader).then(node => {
        if (this.#closed) {
          node.disconnect();
          node.port.close();
          return;
        }
        this.#node = node;
        node.addEventListener('processorerror', () => {
          if (this.#closed) return;
          this.#error = 'PCM AudioWorklet stopped processing';
          this.#node = undefined;
          node.disconnect();
          node.port.close();
          this.#startMutedDrain();
        });
      }).catch(error => { if (!this.#closed) this.#error = error.message; });
    } catch (error) {
      this.#error = error.message;
    }
  }

  stats() {
    return {
      audio_frames: this.#header ? (Atomics.load(this.#header, readPosition) - this.#start) >>> 0 : 0,
      audio_underrun_frames: this.#header ? Atomics.load(this.#header, underrunFrames) : 0,
      audio_state: this.#context?.state,
      audio_sample_rate: this.#context?.sampleRate,
      audio_error: this.#error,
    };
  }

  dispose() {
    this.#closed = true;
    this.#stopMutedDrain();
    this.#node?.disconnect();
    this.#node?.port.close();
    void this.#context?.close().catch(() => {});
  }
}
