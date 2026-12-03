import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import { test } from 'node:test';
import { setImmediate } from 'node:timers/promises';
import { runInNewContext } from 'node:vm';

import { PcmAudioOutput } from '../../web/surfaceflinger/mediacodec_bridge.mjs';

test('muted PCM drains at the sample rate and gives the worklet the next queued frame', async t => {
  let tick, time = 0, context, node, Processor;
  const rate = 48000, capacity = 1024, offset = 16;
  runInNewContext(await readFile(new URL('../../web/gfx/audio_worklet.js', import.meta.url), 'utf8'), {
    SharedArrayBuffer, sampleRate: rate, AudioWorkletProcessor: class {},
    registerProcessor(_, implementation) { Processor = implementation; },
  });
  t.mock.method(performance, 'now', () => time);
  t.mock.method(globalThis, 'setInterval', callback => (tick = callback));
  t.mock.method(globalThis, 'clearInterval', () => { tick = undefined; });
  class AudioContext extends EventTarget {
    audioWorklet = { addModule: async () => {} };
    destination = {};
    state = 'suspended';
    constructor({ sampleRate }) {
      super();
      this.sampleRate = sampleRate;
      context = this;
    }
    resume() { return new Promise(() => {}); }
    async close() { this.state = 'closed'; }
    setState(state) {
      this.state = state;
      this.dispatchEvent(new Event('statechange'));
    }
  }
  class AudioWorkletNode extends EventTarget {
    port = { close() {} };
    constructor(_context, _name, options) {
      super();
      this.processor = new Processor(options);
      node = this;
    }
    connect() {}
    disconnect() {}
  }
  for (const [name, implementation] of Object.entries({ AudioContext, AudioWorkletNode })) {
    const original = Object.getOwnPropertyDescriptor(globalThis, name);
    Object.defineProperty(globalThis, name, { value: implementation, configurable: true });
    t.after(() => {
      if (original) Object.defineProperty(globalThis, name, original);
      else delete globalThis[name];
    });
  }

  const start = 0xffffff00;
  const buffer = new SharedArrayBuffer(offset + 32 + capacity * 8);
  const header = new Uint32Array(buffer, offset, 8);
  const pcm = new Float32Array(buffer, offset + 32);
  header.set([0x57414152, capacity, 2, rate, start + 640, start, 0, 0]);
  for (let i = 0; i < 640; ++i) {
    const at = ((start + i) & (capacity - 1)) * 2;
    pcm[at] = i / 1024;
    pcm[at + 1] = -pcm[at];
  }
  const output = new PcmAudioOutput({ wasmMemory: { buffer } }, offset);
  t.after(() => output.dispose());

  time = 10;
  tick();
  assert.equal(output.stats().audio_state, undefined);
  assert.equal(output.stats().audio_frames, 480);
  assert.equal(header[5], 224, 'The shared read cursor wraps at 32 bits');
  output.unlock();
  await setImmediate();
  assert.equal(output.stats().audio_state, 'suspended');
  time += 2;
  tick();
  assert.equal(output.stats().audio_frames, 576);

  context.setState('running');
  const left = new Float32Array(32), right = new Float32Array(32);
  node.processor.process([], [[left, right]]);
  assert.equal(left[0], 576 / 1024);
  assert.equal(right[31], -607 / 1024);
  time += 10;
  tick();
  assert.equal(output.stats().audio_frames, 608, 'Only the worklet advances the audible cursor');
  assert.equal(tick, undefined);

  context.setState('suspended');
  time += 10;
  tick();
  assert.equal(output.stats().audio_frames, 640, 'Muted drain resumes and stops at the write cursor');
  assert.equal(output.stats().audio_underrun_frames, 0);
});
