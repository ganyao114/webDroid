import assert from 'node:assert/strict';
import { spawnSync } from 'node:child_process';
import { mkdtemp, mkdir, readFile, readdir, rm, stat, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { dirname, join } from 'node:path';
import { test } from 'node:test';
import { fileURLToPath, pathToFileURL } from 'node:url';

import { LauncherAbi, frameTimeNs } from '../../web/launcher/abi_helpers.mjs';
import { cubeName, fallbackDexName, frameworkDexName, launcherName, loadAndroidSystem, loadLauncherAssets, settingsName,
  systemAppNames, systemUiName } from '../../web/launcher/assets.mjs';
import { douyinPackageName, parseDouyinRateSettings, usesHardwareDecoder } from '../../web/launcher/douyin_rate_settings.mjs';
import { createForegroundWorkerApk, stageApk } from '../../web/launcher/foreground_worker_apk.mjs';
import { LauncherHost } from '../../web/launcher/launcher_host.mjs';
import { signalCount } from '../../web/launcher/net_bridge_protocol.mjs';
import { SceneLabelReader } from '../../web/launcher/scene_labels.mjs';
import { mountLauncherPlayground } from '../../web/shell/launcher_playground.mjs';
import { Action, Codec, CodecAction, CodecFlag, CodecStatus, CODEC_AU_SIZE, CODEC_REQUEST_CAPACITY, encoder,
  Flag, HEADER_SIZE, Input, INPUT_CAPACITY, INPUT_SIZE, LAYER_SIZE, Memory, Op,
  PAYLOAD_OFFSET, Ring, Surface } from '../../web/surfaceflinger/abi.mjs';
import { canvasFont, loadAospRoboto } from '../../web/surfaceflinger/atlas_cache.mjs';
import { DisplayListRenderer } from '../../web/surfaceflinger/display_list.mjs';
import { AndroidInputWriter } from '../../web/surfaceflinger/input_ime.mjs';
import { MediaCodecBridge } from '../../web/surfaceflinger/mediacodec_bridge.mjs';
import { sharedSurfaceFlingerReader } from '../../web/surfaceflinger/shared_scene.mjs';
import { connectWorkerHost, hostWorkers } from '../../web/workers/worker_host.mjs';
import { createMilestones, runLauncher3E2E } from './launcher3_e2e.mjs';
import { documentFrom, fire, installBrowser, pointer } from './mock_browser.mjs';
import { launchers, mockLauncherWasm } from './mock_launcher_wasm.mjs';
import { page, stageM9Browser } from './stage_browser.mjs';

const root = fileURLToPath(new URL('../../', import.meta.url));
const e2eHtml = await readFile(join(root, page), 'utf8');
const shellHtml = await readFile(join(root, 'web/shell/index.html'), 'utf8');

const nativeDecode = TextDecoder.prototype.decode;
TextDecoder.prototype.decode = function (source, options) {
  assert(!(source?.buffer instanceof SharedArrayBuffer), 'Chrome rejects a shared input to TextDecoder.decode');
  return nativeDecode.call(this, source, options);
};
test.after(() => { TextDecoder.prototype.decode = nativeDecode; });

function node(args, options = {}) {
  const { status, error, stdout, stderr } = spawnSync(process.execPath, args, { encoding: 'utf8', ...options });
  assert.ifError(error);
  assert.equal(status, 0, stderr);
  return stdout;
}

function mockCodecBridge(t) {
  const requestPointer = 16;
  const stride = 88 + CODEC_AU_SIZE;
  const eventPointer = requestPointer + 16 + CODEC_REQUEST_CAPACITY * stride;
  const memory = new Memory({ HEAPU8: new Uint8Array(new SharedArrayBuffer(eventPointer + 16 + 64 * 32)) });
  const requests = new Ring(memory, requestPointer, CODEC_REQUEST_CAPACITY, stride);
  const events = new Ring(memory, eventPointer, 64, 32);
  let now = 0;
  class VideoDecoder {
    static async isConfigSupported(config) { return { config, supported: true }; }
    constructor({ output }) {
      this.output = output;
      this.state = 'unconfigured';
      this.decodeQueueSize = 0;
      this.submitted = [];
    }
    configure() { this.state = 'configured'; }
    decode(chunk) { ++this.decodeQueueSize; this.submitted.push(chunk); }
    flush() {
      this.flushedAt = this.submitted.length;
      return this.flushResult ?? Promise.resolve();
    }
    close() { this.state = 'closed'; }
  }
  const bridge = new MediaCodecBridge(memory, requestPointer, eventPointer, {
    VideoDecoder, performance: { now: () => now },
    EncodedVideoChunk: class {
      constructor({ data, ...properties }) { Object.assign(this, properties, { data: data.slice() }); }
    },
  }, { compositorVsync: true });
  t.after(() => bridge.dispose());
  function request(action, id = 1, { flags = 0, token = 0, timestamp = 0, data = [] } = {}) {
    const slot = requests.reserve();
    assert.notEqual(slot, -1);
    const p = requests.offset(slot);
    memory.bytes.fill(0, p, p + 88);
    memory.words.set([action, id, Codec.VP9, flags, 320, 180, data.length, token], p / 4);
    memory.view.setBigInt64(p + 32, BigInt(timestamp), true);
    memory.bytes.set(data, p + 88);
    requests.publish();
  }
  function output(id, timestamp) {
    const frame = { timestamp, displayWidth: 320, displayHeight: 180, closes: 0, close() { ++this.closes; } };
    bridge.latest(id).decoder.output(frame);
    return frame;
  }
  function statuses() {
    const result = [];
    for (let p; (p = events.peek()); events.consume()) result.push([memory.u32(p), memory.u32(p + 4)]);
    return result;
  }
  return { bridge, request, requests, output, statuses, setTime: time => { now = time; } };
}

test('codec releases present one frame per vsync and keep scheduled frames until due', async t => {
  const { bridge, request, output, setTime } = mockCodecBridge(t);
  request(CodecAction.CONFIGURE, 1, { flags: CodecFlag.MANAGED_OUTPUT });
  request(CodecAction.CONFIGURE, 2);
  bridge.pump();
  await new Promise(setImmediate);
  const frames = [0, 33333, 66666, 100000].map(timestamp => output(1, timestamp));
  const unmanaged = [0, 33333].map(timestamp => output(2, timestamp));

  request(CodecAction.RELEASE_OUTPUT, 1, { flags: CodecFlag.RENDER, token: 3, timestamp: 45_000 });
  request(CodecAction.RELEASE_OUTPUT, 1, { flags: CodecFlag.RENDER, token: 1 });
  bridge.pump();
  request(CodecAction.RELEASE_OUTPUT, 1, { flags: CodecFlag.RENDER, token: 2 });
  request(CodecAction.RELEASE_OUTPUT, 1, { token: 4 });
  bridge.pump();
  assert.equal(bridge.latest(1).frame, null);
  assert.equal(bridge.latest(2).frame, null);
  assert.equal(bridge.serial, 0);
  assert.deepEqual(frames.map(frame => frame.closes), [0, 0, 0, 1]);

  bridge.advancePresentation();
  assert.equal(bridge.latest(1).frame, frames[0]);
  assert.equal(bridge.latest(2).frame, unmanaged[0]);
  bridge.advancePresentation();
  assert.equal(bridge.serial, 2, 'Repeated presentation within the same vsync cannot advance a stream');
  setTime(16.67);
  bridge.pump();
  assert.equal(bridge.latest(1).frame, frames[0]);
  assert.equal(frames[0].closes, 0);
  bridge.advancePresentation();
  assert.equal(bridge.latest(1).frame, frames[0], 'A 30 FPS burst keeps its media cadence');
  setTime(33.33);
  bridge.advancePresentation();
  assert.equal(bridge.latest(1).frame, frames[1]);
  assert.equal(bridge.latest(2).frame, unmanaged[1]);
  assert.equal(frames[0].closes, 1);
  setTime(44);
  bridge.advancePresentation();
  assert.equal(bridge.latest(1).frame, frames[1]);
  setTime(50);
  bridge.advancePresentation();
  assert.equal(bridge.latest(1).frame, frames[2]);
  assert.equal(bridge.telemetry.presented, 5);
  assert.equal(bridge.presentationDrops, 0);
  bridge.dispose();
  assert.deepEqual([...frames, ...unmanaged].map(frame => frame.closes), [1, 1, 1, 1, 1, 1]);
});

test('codec catch-up closes and counts only stale queued frames', async t => {
  const { bridge, request, output, setTime } = mockCodecBridge(t);
  request(CodecAction.CONFIGURE);
  bridge.pump();
  await new Promise(setImmediate);
  const frames = [0, 30, 120, 150].map(time => {
    setTime(time);
    return output(1, time * 1000);
  });
  setTime(150);
  bridge.advancePresentation();
  assert.equal(bridge.latest(1).frame, frames[1]);
  assert.deepEqual(frames.map(frame => frame.closes), [1, 0, 0, 0]);
  assert.equal(bridge.presentationDrops, 1);
  setTime(167);
  bridge.advancePresentation();
  assert.equal(bridge.latest(1).frame, frames[2]);
});

test('codec keeps guest leases and resumes drawing after presentation stalls', async t => {
  const { bridge, request, output, statuses, setTime } = mockCodecBridge(t);
  request(CodecAction.CONFIGURE, 1, { flags: CodecFlag.MANAGED_OUTPUT });
  bridge.pump();
  await new Promise(setImmediate);
  assert.deepEqual(statuses(), [[1, CodecStatus.CONFIGURED]]);

  const held = output(1, 0);
  assert.deepEqual(statuses(), [[1, CodecStatus.DECODED]]);
  const released = [];
  for (let i = 0; i < 2 * bridge.outputCapacity; ++i) {
    const time = Math.min(i, bridge.outputCapacity) * 33;
    setTime(time);
    released.push(output(1, i * 33_333));
    request(CodecAction.RELEASE_OUTPUT, 1, { flags: CodecFlag.RENDER, token: i + 2 });
    bridge.pump();
    assert.deepEqual(statuses(), [[1, CodecStatus.DECODED]]);
  }

  const decoder = bridge.latest(1);
  assert.equal(bridge.telemetry.errors, 0);
  assert.equal(decoder.outputs.get(1), held);
  assert.equal(held.closes, 0);
  assert.equal(decoder.outputs.size + decoder.scheduled.length, bridge.outputCapacity);
  assert.equal(bridge.presentationDrops, released.length - decoder.scheduled.length);
  assert.equal(released.filter(frame => frame.closes === 1).length, bridge.presentationDrops);

  const expected = decoder.scheduled[0].frame;
  bridge.advancePresentation();
  assert.equal(decoder.frame, expected);
  assert.equal(expected.closes, 0);
  bridge.dispose();
  assert([held, ...released].every(frame => frame.closes === 1));
});

test('codec releases and other streams pass saturated input without consuming its ring slot', async t => {
  const { bridge, request, requests, output, statuses } = mockCodecBridge(t);
  for (const id of [1, 2, 3]) request(CodecAction.CONFIGURE, id, { flags: CodecFlag.MANAGED_OUTPUT });
  bridge.pump();
  await new Promise(setImmediate);
  statuses();
  const decoder = bridge.latest(1).decoder;
  const frame = output(1, 0);
  decoder.decodeQueueSize = 8;
  Atomics.store(requests.memory.words, requests.index, 0xfffffffd);
  Atomics.store(requests.memory.words, requests.index + 1, 0xfffffffd);
  const head = requests.readIndex;
  request(CodecAction.AU, 1, { data: [0x10], timestamp: 1000 });
  request(CodecAction.AU, 1, { data: [0x20], timestamp: 2000 });
  request(CodecAction.RELEASE_OUTPUT, 1, { flags: CodecFlag.RENDER, token: 1 });
  request(CodecAction.FLUSH, 2);
  request(CodecAction.CLOSE, 3);
  bridge.pump();
  await new Promise(setImmediate);
  assert.equal(requests.readIndex, head);
  assert.deepEqual(decoder.submitted, []);
  assert.deepEqual(statuses(), [[1, CodecStatus.DECODED], [3, CodecStatus.CLOSED], [2, CodecStatus.FLUSHED]]);
  bridge.advancePresentation();
  assert.equal(bridge.latest(1).frame, frame);

  decoder.decodeQueueSize = 6;
  decoder.ondequeue();
  assert.equal(requests.readIndex, requests.writeIndex);
  assert.deepEqual(decoder.submitted.map(chunk => [chunk.timestamp, ...chunk.data]), [[1000, 0x10], [2000, 0x20]]);
  assert.deepEqual(statuses(), [], 'Bypassed requests must run only once');

  request(CodecAction.AU, 1, { data: [0x30] });
  request(CodecAction.CLOSE, 1);
  bridge.pump();
  assert.equal(decoder.submitted.length, 2, 'Closing a saturated decoder cancels its waiting input');
  assert.equal(decoder.state, 'closed');
  assert.equal(frame.closes, 1);
  assert.equal(requests.readIndex, requests.writeIndex);
});

test('codec flush submits waiting access units before the fence and lets releases pass', async t => {
  const { bridge, request, requests, output, statuses } = mockCodecBridge(t);
  request(CodecAction.CONFIGURE, 1, { flags: CodecFlag.MANAGED_OUTPUT });
  bridge.pump();
  await new Promise(setImmediate);
  const decoder = bridge.latest(1).decoder;
  decoder.decodeQueueSize = 8;
  const flush = Promise.withResolvers();
  decoder.flushResult = flush.promise;
  const frame = output(1, 0);
  statuses();
  request(CodecAction.AU, 1, { data: [0x10] });
  request(CodecAction.FLUSH, 1);
  request(CodecAction.AU, 1, { data: [0x20], flags: CodecFlag.KEY });
  request(CodecAction.RELEASE_OUTPUT, 1, { token: 1 });
  bridge.pump();
  assert.equal(decoder.flushedAt, 1);
  assert.equal(decoder.submitted.length, 1);
  assert.equal(frame.closes, 1);
  assert.deepEqual(statuses(), []);
  decoder.decodeQueueSize = 0;
  flush.resolve();
  await new Promise(setImmediate);
  assert.deepEqual(statuses(), [[1, CodecStatus.FLUSHED]]);
  assert.deepEqual(decoder.submitted.map(chunk => [chunk.type, ...chunk.data]), [['delta', 0x10], ['key', 0x20]]);
  assert.equal(requests.readIndex, requests.writeIndex);
});

test('the page releases completed foreground helpers and terminates the rest on close', { timeout: 5_000 }, async t => {
  const workers = [];
  class MockWorker extends EventTarget {
    stopped = Promise.withResolvers();
    constructor(url, options) {
      super();
      assert(url.pathname.endsWith('/hosted_worker.mjs'));
      assert.equal(options.type, 'module');
      this.name = options.name;
      workers.push(this);
    }
    postMessage({ script, endpoint }, transfer) {
      assert.equal(script, 'https://example.test/helper.mjs');
      assert.deepEqual(transfer, [endpoint]);
      this.endpoint = endpoint;
      endpoint.onmessage = ({ data: { bytes, reply } }) => reply.postMessage(bytes, [bytes.buffer]);
    }
    terminate() {
      assert(!this.terminated, `${this.name} was terminated twice`);
      this.terminated = true;
      this.endpoint.close();
      this.stopped.resolve();
    }
  }
  const original = Object.getOwnPropertyDescriptor(globalThis, 'Worker');
  Object.defineProperty(globalThis, 'Worker', { configurable: true, value: MockWorker });
  t.after(() => {
    if (original) Object.defineProperty(globalThis, 'Worker', original);
    else delete globalThis.Worker;
  });

  const { port1, port2 } = new MessageChannel();
  const closeWorkers = hostWorkers(port1);
  const HostedWorker = connectWorkerHost(port2);
  const url = new URL('https://example.test/helper.mjs');
  const reader = new HostedWorker(url, { name: 'reader' });
  const pthread = new HostedWorker(url, { name: 'em-pthread' });
  const { port1: reply, port2: sendReply } = new MessageChannel();
  t.after(() => {
    closeWorkers();
    reader.terminate();
    pthread.terminate();
    port2.close();
    reply.close();
  });

  const message = new Promise(resolve => { reply.onmessage = ({ data }) => resolve(data); });
  const bytes = Uint8Array.of(1, 2, 3);
  pthread.postMessage({ bytes, reply: sendReply }, [bytes.buffer, sendReply]);
  assert.equal(bytes.byteLength, 0);
  assert.deepEqual(await message, Uint8Array.of(1, 2, 3));
  assert.deepEqual(workers.map(({ name }) => name), ['reader', 'em-pthread']);

  reader.terminate();
  reader.terminate();
  await workers[0].stopped.promise;
  assert.equal(workers[1].terminated, undefined);

  const late = new HostedWorker(url, { name: 'late' });
  closeWorkers();
  assert.equal(workers[1].terminated, true);
  late.terminate();
  await new Promise(resolve => setImmediate(resolve));
  assert.equal(workers.length, 2);
});

const stagingLocks = globalThis.navigator?.locks;

function stagingStorage(t, locks) {
  const state = { files: new Map(), written: 0, truncated: false, quota: Infinity };
  const directory = {
    async *entries() { yield* state.files; },
    async removeEntry(name) { state.files.delete(name); },
    async getFileHandle(name, { create }) {
      if (create && !state.files.has(name)) {
        let stored = new Blob();
        state.files.set(name, {
          kind: 'file', name,
          async getFile() { return stored; },
          async createWritable() {
            let pending;
            return {
              async write(blob) {
                assert(blob instanceof Blob);
                const files = await Promise.all([...state.files.values()].map(file => file.getFile()));
                if (files.reduce((sum, file) => sum + file.size, blob.size) > state.quota)
                  throw new DOMException('Test storage is full', 'QuotaExceededError');
                state.written += blob.size;
                pending = blob;
              },
              async close() { stored = state.truncated ? pending.slice(0, 1) : pending; },
              async abort() { pending = undefined; },
            };
          },
        });
      }
      return state.files.get(name);
    },
  };
  const original = Object.getOwnPropertyDescriptor(globalThis, 'navigator');
  Object.defineProperty(globalThis, 'navigator', { configurable: true, value: { locks, storage: {
    getDirectory: async () => ({ async getDirectoryHandle(name, { create }) {
      assert.equal(name, 'wa-apk-stage-v1');
      assert(create);
      return directory;
    } }),
  } } });
  t.after(() => {
    if (original) Object.defineProperty(globalThis, 'navigator', original);
    else delete globalThis.navigator;
  });
  return state;
}

test('Douyin rate policy reads both Android preferences and Keva records in a worker', () => {
  const key = 'bitrate_manager_sp_rate_setting';
  const xml = `shared_prefs/${key}.xml`;
  const keva = `files/keva/repo/${key}/${key}.blk`;
  const hardware = '{"status_code":0,"player_type_v2":{"player_type":0,"h264_decode_type":1}}';
  const entry = (text, modified) => ({ data: new TextEncoder().encode(text), modified });
  const standard = parseDouyinRateSettings(new Map([[xml, entry(
    `<map><string name="${key}">${hardware.replaceAll('"', '&#34;')}</string></map>`, 1)]]));
  assert.equal(standard.storage, 'shared_prefs');
  assert.deepEqual(standard.decoder, { player: 0, h264: 1, bytevc1: -1 });
  assert(usesHardwareDecoder(standard));
  assert.equal(parseDouyinRateSettings(new Map([[xml, entry(
    `<map><string name="${key}">${hardware}</string>`, 1)]])), null);

  const records = parseDouyinRateSettings(new Map([[keva, entry(
    `${key}\0{"bad":\0${hardware}\0{"status_code":0}\0`, 2)]]));
  assert.equal(records.storage, 'keva');
  assert(usesHardwareDecoder(records));
  const newer = parseDouyinRateSettings(new Map([[keva, entry(
    `${key}\0${hardware}\0${hardware.replace('h264_decode_type":1', 'h264_decode_type":0')}\0`, 3)]]));
  assert.equal(newer.modified, 3);
  assert.equal(usesHardwareDecoder(newer), false);
});

for (const [description, videoUploads, saved] of [
  ['checkpoints the guest before replacing its software player', 0, true],
  ['drains the guest when its expedited checkpoint fails', 0, false],
  ['keeps the guest when the player already displays hardware video', 1, true],
]) test(`Douyin ${description}`, async t => {
  stagingStorage(t);
  const document = documentFrom('<body><div id="surface"></div></body>');
  document.defaultView = new EventTarget();
  const surface = document.querySelector('#surface');
  const size = { width: 480, height: 800, densityDpi: 160, pixelRatio: 1 };
  const checkpoint = Promise.withResolvers();
  const replacementStarted = Promise.withResolvers();
  const foregrounds = [], compositors = [], errors = [];
  const memory = new SharedArrayBuffer(1024 * 1024);
  class Worker extends EventTarget {
    requests = [];
    constructor(url) {
      super();
      this.foreground = url.pathname.endsWith('/foreground_worker.mjs');
      (this.foreground ? foregrounds : compositors).push(this);
    }
    publish(data) { this.dispatchEvent(new MessageEvent('message', { data })); }
    async postMessage({ id, op }) {
      this.requests.push(op);
      let result;
      if (this.foreground && op === 'open') {
        result = { compositorScene: { memory, input: 16 }, display: size,
          networkSignals: new Int32Array(new SharedArrayBuffer(signalCount * Int32Array.BYTES_PER_ELEMENT)),
          webviewRequests: 256_000, webviewEvents: 512_000 };
      }
      if (this === foregrounds[0] && op === 'prepareShutdown') result = await checkpoint.promise;
      if (this === foregrounds[1] && op === 'start') replacementStarted.resolve();
      this.publish({ id, result });
    }
    terminate() { this.terminated = true; }
  }
  for (const [name, value] of Object.entries({ Worker, ResizeObserver: class { observe() {} disconnect() {} } })) {
    const original = Object.getOwnPropertyDescriptor(globalThis, name);
    Object.defineProperty(globalThis, name, { configurable: true, value });
    t.after(() => original ? Object.defineProperty(globalThis, name, original) : delete globalThis[name]);
  }
  let ready = 0;
  const app = createForegroundWorkerApk({ surface, assets: {}, viewport: () => size,
    launch: { package: douyinPackageName, apkName: 'fixture.apk' },
    onReady: () => ++ready, onError: error => errors.push(error) });
  const frame = (worker, labels, inputModal, uploads = 0) => worker.publish({ type: 'frame', size, layout: [], labels,
    inputModal, stats: { presentedFrames: 1, videoUploads: uploads } });
  try {
    await app.start(new Blob(['fixture']));
    const [guest] = foregrounds;
    const state = { package: douyinPackageName, versionName: '41.3.0', inputEventsProcessed: 2,
      appDataRestoredFiles: 0, douyinRateSettingsRestored: false,
      douyinRateSettings: { decoder: { player: 0, h264: 1, bytevc1: 1 } }, douyinRateSettingsObservedAt: Date.now() };
    guest.publish({ type: 'state', state });
    frame(compositors[0], [{ text: '用户协议及隐私保护' }], true);
    assert.equal(ready, 1);
    assert(!guest.requests.includes('prepareShutdown'));

    frame(compositors[0], [], false, videoUploads);
    if (videoUploads) {
      assert(!guest.requests.includes('prepareShutdown'));
      assert.equal(foregrounds.length, 1);
      assert.equal(app.stats().douyinRestartMs, undefined);
      return;
    }
    assert(guest.requests.includes('prepareShutdown'));
    assert.equal(foregrounds.length, 1);
    assert.equal(guest.terminated, undefined);
    checkpoint.resolve(saved);
    await replacementStarted.promise;
    assert.equal(guest.terminated, true);
    assert.equal(compositors[0].terminated, true);
    assert.equal(guest.requests.includes('drain'), !saved);
    assert(app.stats().douyinCheckpointMs >= app.stats().douyinRestartMs);
    assert.deepEqual(errors, []);
  } finally {
    checkpoint.resolve(false);
    await app.close();
  }
});

test('APK staging writes once and reuses the OPFS entry after close', async t => {
  const storage = stagingStorage(t, stagingLocks);
  const apk = new Blob(['staged APK']);
  const signal = new AbortController().signal;
  const cold = await stageApk('test.launcher', apk, signal);
  assert.equal(storage.written, apk.size);
  assert.equal(cold.handle.name, `test.launcher-${cold.apkKey}.apk`);
  await cold.remove();
  assert.equal(storage.files.get(cold.handle.name), cold.handle);

  const warm = await stageApk('test.launcher', new Blob([apk]), signal);
  assert.equal(warm.handle, cold.handle);
  assert.equal(storage.written, apk.size);
  await warm.remove();
  assert.equal(storage.files.get(warm.handle.name), warm.handle);
});

test('APK staging serializes writers and evicts only idle versions of the same package',
  { skip: !stagingLocks }, async t => {
    const storage = stagingStorage(t, stagingLocks);
    const original = new Blob(['old APK']), update = new Blob(['new APK']);
    const signal = new AbortController().signal;
    const [first, second] = await Promise.all([
      stageApk('test.launcher', original, signal), stageApk('test.launcher', original, signal),
    ]);
    t.after(() => Promise.all([first.remove(), second.remove()]));
    assert.equal(first.handle, second.handle);
    assert.equal(storage.written, original.size);
    await first.remove();

    const other = await stageApk('test.launcher.other', original, signal);
    await other.remove();
    const updated = await stageApk('test.launcher', update, signal);
    const waitForEviction = () => stagingLocks.request('wa-apk-stage-v1/package/test.launcher-', () => {});
    await updated.remove();
    await waitForEviction();
    assert(storage.files.has(first.handle.name), 'The second reader still holds the old version');

    await second.remove();
    const warm = await stageApk('test.launcher', update, signal);
    await warm.remove();
    await waitForEviction();
    assert.deepEqual([...storage.files.keys()], [other.handle.name, updated.handle.name]);
    assert.equal(storage.written, 2 * original.size + update.size);
  });

test('APK staging repairs an incomplete write without move or Web Locks', async t => {
  const storage = stagingStorage(t);
  const apk = new Blob(['staged APK']);
  const signal = new AbortController().signal;
  storage.truncated = true;
  await assert.rejects(stageApk('test.launcher', apk, signal), /Incomplete staged APK/);
  storage.truncated = false;
  const staged = await stageApk('test.launcher', apk, signal);
  assert.equal((await staged.handle.getFile()).size, apk.size);
  assert.equal(storage.written, 2 * apk.size);
  await staged.remove();
});

test('APK staging reclaims an idle version when the replacement would exceed quota',
  { skip: !stagingLocks }, async t => {
    const storage = stagingStorage(t, stagingLocks);
    const first = new Blob(['old APK']), second = new Blob(['new APK']);
    storage.quota = first.size;
    const signal = new AbortController().signal;
    const old = await stageApk('test.launcher', first, signal);
    t.after(() => old.remove());
    await assert.rejects(stageApk('test.launcher', second, signal), { name: 'QuotaExceededError' });
    assert.equal(storage.files.get(old.handle.name), old.handle);

    await old.remove();
    const staged = await stageApk('test.launcher', second, signal);
    t.after(() => staged.remove());
    assert.equal(await (await staged.handle.getFile()).text(), 'new APK');
    assert.deepEqual([...storage.files.keys()], [staged.handle.name]);
  });

test('all owned JavaScript and HTML modules parse, and Chrome help exits without a browser', async () => {
  for (const folder of ['web/launcher', 'web/shell', 'web/surfaceflinger', 'tests/m9_launcher3_chrome_e2e']) {
    for (const name of await readdir(join(root, folder), { recursive: true })) {
      if (name.endsWith('.mjs')) node(['--check', join(root, folder, name)]);
    }
  }
  for (const html of [shellHtml, e2eHtml]) {
    const modules = [...html.matchAll(/<script type="module">([\s\S]*?)<\/script>/g)];
    assert(modules.length > 0);
    for (const [, source] of modules) node(['--input-type=module', '--check'], { input: source });
  }
  const help = node([join(root, 'tests/m9_launcher3_chrome_e2e/run_chrome_e2e.mjs'), '--help']);
  for (const flag of ['wasm-build', 'host-build', 'chrome', 'headed', 'backend', 'screenshot-home',
    'screenshot-allapps', 'screenshot-app', 'screenshot-settings', 'timeout']) assert(help.includes(`--${flag}`));
  assert(shellHtml.includes("params.get('mode') === 'apk'"));
  assert(shellHtml.includes("await import('./runtime.mjs')"));
  assert.equal(await loadAospRoboto(), false);
  assert.equal(canvasFont(16, 400, 0), '400 16px "AOSP Roboto", Roboto, sans-serif');
  assert.equal(canvasFont(16, 400, 1), canvasFont(16, 400, 0));
});

test('stages actual browser module paths and resolves APK/DEX artifacts from the host build', async () => {
  const temp = await mkdtemp(join(tmpdir(), 'm9-launcher-node-'));
  const wasmBuild = join(temp, 'wasm'), hostBuild = join(temp, 'host'), staged = join(temp, 'http');
  const robotoRoot = join(temp, 'roboto');
  const options = { wasmBuild, hostBuild, robotoRoot };
  try {
    async function put(build, name, data) {
      const path = join(build, name);
      await mkdir(dirname(path), { recursive: true });
      await writeFile(path, data);
    }
    const wasmFile = 'android_system.wasm';
    await put(robotoRoot, 'font/3.005/Roboto-Regular.ttf', Uint8Array.of(0, 1, 0, 0));
    await put(robotoRoot, 'NOTICE', 'Roboto fixture notice\n');
    await put(wasmBuild, wasmFile, Uint8Array.of(0, 97, 115, 109));
    await put(wasmBuild, 'android_system.mjs', 'export default async ({ locateFile } = {}) => ({ locateFile });\n');
    const systemRoot = 'runtime/android_system';
    await put(hostBuild, `${systemRoot}/aosp17-ui/${fallbackDexName}`, Uint8Array.of(1, 255));
    await put(hostBuild, `${systemRoot}/upstream-framework/framework-res-upstream.apk`, Uint8Array.of(2, 254));
    await put(hostBuild, `${systemRoot}/upstream-framework/${frameworkDexName}`, Uint8Array.of(8, 248));
    await put(hostBuild, 'tests/m6_apk_chrome_e2e/wa_cube_app.apk', Uint8Array.of(3, 253));
    await put(hostBuild, 'tests/m8_aosp17_launcher3_apk/apk/Launcher3.apk', Uint8Array.of(6, 250));
    await put(hostBuild, `${systemRoot}/launcher/${systemUiName}`, Uint8Array.of(7, 249));
    for (const name of systemAppNames.filter(name => name !== settingsName))
      await put(hostBuild, `${systemRoot}/upstream-apps/${name}`, Uint8Array.of(4, 252));
    await assert.rejects(stageM9Browser(staged, options), /Launcher3-upstream\.apk/);
    await put(hostBuild, `${systemRoot}/launcher/${launcherName}`, Uint8Array.of(6, 250));
    await put(hostBuild, `${systemRoot}/launcher/upstream_provenance.json`, JSON.stringify({
      tag: 'android-17.0.0_r1',
      launcher_source_counts: { java: { verbatim: 385, patched: 17 }, kt: { verbatim: 452, patched: 25 } },
    }));
    await assert.rejects(stageM9Browser(staged, options), /Settings-upstream\.apk/);
    await put(hostBuild, `${systemRoot}/upstream-settings/${settingsName}`, Uint8Array.of(4, 252));
    await stageM9Browser(staged, options);
    assert.deepEqual(await readFile(join(staged, 'build/fonts/Roboto-Regular.ttf')),
      await readFile(join(robotoRoot, 'font/3.005/Roboto-Regular.ttf')));
    assert.deepEqual(await readFile(join(staged, 'build/fonts/NOTICE')), await readFile(join(robotoRoot, 'NOTICE')));
    const files = await readdir(staged, { recursive: true });
    for (const name of files.filter(path => path.endsWith('.mjs'))) {
      const path = join(staged, name);
      const source = await readFile(path, 'utf8');
      const imports = /(?:\bfrom\s*|\bimport\s*(?:\(\s*)?)["'](\.[^"']+)["']/g;
      for (const [, imported] of source.matchAll(imports)) assert((await stat(join(dirname(path), imported))).isFile());
    }
    const imports = [page, 'web/shell/index.html', 'web/gfx/audio_worklet.js', 'tests/m1_chrome_ndk_cube/m1_jit_registry.mjs'];
    for (const name of imports) assert((await stat(join(staged, name))).isFile());
    globalThis.self = new EventTarget();
    try {
      await import(pathToFileURL(join(staged, 'tests/m6_apk_chrome_e2e/m6_apk_worker.mjs')));
      await import(pathToFileURL(join(staged, 'web/launcher/foreground_worker.mjs')));
      await import(pathToFileURL(join(staged, 'web/shell/runtime.mjs')));
    } finally {
      delete globalThis.self;
    }
    const base = pathToFileURL(join(staged, 'build') + '/');
    const system = await loadAndroidSystem({ base });
    assert.equal(system.locateFile(wasmFile), new URL(wasmFile, base).href);

    const originalFetch = globalThis.fetch;
    globalThis.fetch = async url => {
      try { return new Response(await readFile(url)); }
      catch (error) {
        if (error.code !== 'ENOENT') throw error;
        return new Response(null, { status: 404 });
      }
    };
    try {
      const assets = await loadLauncherAssets({ base });
      assert.deepEqual(assets.apks.map(({ name }) => name), [cubeName, ...systemAppNames]);
      assert.deepEqual(assets.resources, Uint8Array.of(2, 254));
      assert.deepEqual(assets.frameworkDex, Uint8Array.of(8, 248));
      assert.deepEqual(assets.fallbackDex, Uint8Array.of(1, 255));
      assert.deepEqual(assets.systemUi, Uint8Array.of(7, 249));
      assert.equal(assets.launcherSources, 879);
      await rm(new URL(systemUiName, base));
      await assert.rejects(loadLauncherAssets({ base }), /Could not fetch SystemUI-upstream\.apk \(HTTP 404\)/);
    } finally {
      globalThis.fetch = originalFetch;
    }
  } finally {
    await rm(temp, { recursive: true, force: true });
  }
});

test('preserves launcher timing, shared scene snapshots and queued Back presses', () => {
  const fake = mockLauncherWasm();
  assert.throws(() => new LauncherAbi({ ...fake.module, _wa_system_launcher_create: undefined }),
    /missing _wa_system_launcher_create/);
  assert.equal(frameTimeNs(12_345.6789), 12_345_678_900n);
  assert.equal(frameTimeNs(-1), 0n);
  const abi = new LauncherAbi(fake.module);
  try {
    abi.create({ width: 960, height: 660, densityDpi: 160 }, 'zh-CN');
    assert.equal(abi.state().booted, false);
    assert.equal(abi.state().systemUiMounted, false);
    assert.equal(abi.consumeLaunch(), null);
    const tick = fake.module._wa_system_launcher_tick;
    fake.module._wa_system_launcher_tick = () => -16;
    assert.equal(abi.tick(16), false, 'Retry a frame borrowed by the compositor');
    fake.module._wa_system_launcher_tick = () => 0;
    assert.equal(abi.tick(32), true);
    fake.module._wa_system_launcher_tick = tick;
    assert.throws(() => abi.installApk('坏.apk', Uint8Array.of(99, 1)), /-22.*无效 APK/);
    assert.throws(() => abi.installApk('bad\0.apk', Uint8Array.of(5, 250)), /Invalid launcher C string/);
    assert.equal(fake.allocations.size, 1);
  } finally {
    abi.dispose();
  }
  abi.dispose();
  assert.equal(fake.allocations.size, 0);
  assert.equal(fake.calls.filter(([name]) => name === 'destroy').length, 1);

  const shared = new SharedArrayBuffer(16 + INPUT_SIZE * INPUT_CAPACITY);
  const memory = new Memory({ HEAPU8: new Uint8Array(shared) });
  const input = new AndroidInputWriter(memory, 0);
  const ring = input.ring;
  ring.publish(INPUT_CAPACITY - 1);
  assert.equal(input.pressKey(4, 20), false);
  assert.equal(ring.writeIndex, INPUT_CAPACITY - 1);
  assert.equal(ring.dropped, 0);
  ring.consume();
  assert.equal(input.pressKey(4, 20), true);
  assert.equal(ring.writeIndex, INPUT_CAPACITY + 1);
  for (const [slot, action] of [[INPUT_CAPACITY - 1, Action.DOWN], [0, Action.UP]]) {
    const entry = ring.offset(slot);
    assert.deepEqual([memory.u32(entry), memory.u32(entry + 4), memory.u32(entry + 12)], [Input.KEY, action, 4]);
  }

  verifySharedPresentation();
});

function verifySharedPresentation() {
  const memory = new SharedArrayBuffer(32768);
  const scene = { memory, published: 0, frameLocks: 4, frame0: 1024, frame1: 16384, frame2: 24576,
    bitmapReader: 16, bitmapGeneration: 20, bitmapEntries: 24, bitmapSlots: 1 };
  const words = new Uint32Array(memory), bytes = new Uint8Array(memory), view = new DataView(memory);
  const { module, readFrame } = sharedSurfaceFlingerReader(scene);
  function publish(pointer, sequence, modal) {
    let offset = PAYLOAD_OFFSET;
    const labels = modal ? ['@author', '检测到更新', '以后再说'] : ['@author'];
    for (const [i, text] of labels.entries()) {
      const layer = pointer + HEADER_SIZE + i * LAYER_SIZE, record = pointer + offset;
      const label = encoder.encode(text), size = (44 + label.length + 3) & ~3;
      const layerWords = new Uint32Array(memory, layer, LAYER_SIZE / 4);
      const geometry = new Float32Array(memory, layer, LAYER_SIZE / 4);
      layerWords[0] = i + 1;
      geometry[5] = geometry[6] = 100;
      geometry[9] = geometry[10] = geometry[12] = 1;
      layerWords.set([Flag.VISIBLE | (i ? Flag.INPUT_MODAL : 0), Surface.DISPLAY_LIST, 0, offset, size], 19);
      view.setUint16(record, Op.TEXT, true);
      view.setUint16(record + 2, size, true);
      words.set([44, label.length], record / 4 + 1);
      // The modal's right-aligned anchor lies outside the viewport, but its glyphs are visible.
      view.setFloat32(record + 12, i ? 108 : 5, true);
      view.setFloat32(record + 16, 25 + i * 20, true);
      view.setFloat32(record + 24, 16, true);
      words.set([400, i ? 2 : 0, 0xff000000], record / 4 + 7);
      bytes.set(label, record + 44);
      offset += size;
    }
    words.set([0x31464157, 1, offset, sequence, labels.length, HEADER_SIZE, PAYLOAD_OFFSET,
      offset - PAYLOAD_OFFSET, 100, 100, 160, 0], pointer / 4);
  }

  publish(scene.frame0, 1, true);
  const packet = readFrame();
  assert.equal(words[1], 0, 'A frame passed to the renderer must already be released');
  bytes.fill(0, scene.frame0, scene.frame1);
  Atomics.store(words, 2, 0x80000000);
  Atomics.store(words, 0, 1);
  assert.equal(readFrame().sequence, 1, 'A racing publication must retain the local frame');

  const browser = installBrowser(documentFrom(e2eHtml));
  try {
    const renderer = new DisplayListRenderer(new Memory(module), 0, {
      maxTextureSize: 4096, texture: (width, height) => ({ width, height }), uploadSource() {}, destroyTexture() {},
    }, { reportLabels: true });
    renderer.buildFrame(packet, 1);
    const visibleInstances = renderer.count;
    assert.equal(renderer.inputModal, true);
    assert.deepEqual(renderer.labels.map(label => label.text), ['@author', '检测到更新', '以后再说']);
    assert(renderer.labels.every(({ x, y }) => x > 0 && x < 100 && y > 0 && y < 100));
    publish(scene.frame2, 2, false);
    Atomics.store(words, 0, 2);
    renderer.buildFrame(readFrame(), 1);
    assert.equal(renderer.inputModal, false);
    assert.deepEqual(renderer.labels.map(label => label.text), ['@author']);
    const reader = new SceneLabelReader();
    assert.deepEqual(reader.read(readFrame()).map(label => label.text), ['@author']);
    publish(scene.frame2, 3, true);
    words[(scene.frame2 + HEADER_SIZE + 76) / 4] |= Flag.INPUT_TRANSPARENT;
    const transparent = readFrame();
    renderer.buildFrame(transparent, 1);
    assert.equal(renderer.count, visibleInstances, 'The activity behind the modal still draws');
    assert.deepEqual(renderer.labels.map(label => label.text), ['检测到更新', '以后再说']);
    assert(!reader.read(transparent).some(({ text }) => text === '@author'));
    renderer.dispose();
  } finally {
    browser.close();
  }
}

test('only the matching CDP ID releases a screenshot milestone', async () => {
  const channel = createMilestones();
  const captured = channel.wait('screenshot-home');
  assert.deepEqual(channel.request, { id: 1, step: 'screenshot-home' });
  assert.equal(channel.acknowledge(2), false);
  assert.equal(channel.acknowledge(1), true);
  await captured;
  assert.equal(channel.request, undefined);
  const aborted = channel.wait('screenshot-app');
  channel.cancel(new Error('Browser stopped'));
  await assert.rejects(aborted, /Browser stopped/);
});

test('runs the complete browser journey at 60 Hz using the real compositor, DOM input and WorkerClient', async () => {
  const document = documentFrom(e2eHtml), browser = installBrowser(document, { search: '?backend=auto' });
  const fake = mockLauncherWasm();
  let fontLoads = 0;
  const fonts = document.fonts = new Set();
  fonts.check = spec => spec === '16px "AOSP Roboto"' && [...fonts].some(face => face.status === 'loaded');
  document.defaultView.FontFace = class {
    constructor(family, source, { weight }) {
      this.family = family;
      assert.equal(family, 'AOSP Roboto');
      assert.match(source, /\/build\/fonts\/Roboto-Regular\.ttf"\) format\("truetype"\)/);
      assert.equal(weight, '100 900');
    }
    async load() {
      ++fontLoads;
      await Promise.resolve();
      this.status = 'loaded';
      return this;
    }
  };
  const readFontMetrics = fake.module._wa_sf_font_metrics;
  fake.module._wa_sf_font_metrics = scene => {
    assert(fonts.check('16px "AOSP Roboto"'), 'Roboto must load before SurfaceFlinger calibrates');
    return readFontMetrics(scene);
  };
  const screenshots = [], steps = [];
  try {
    await browser.ready();
    const journey = runLauncher3E2E(fake.options);
    for (let frame = 0; frame < 450 && !globalThis.__waM9LauncherResult; ++frame) {
      await browser.step();
      const control = globalThis.__waM9Launcher;
      const request = control.request;
      if (!request) continue;
      const { id, step, point, from, to, text } = request;
      steps.push(step);
      const canvas = document.querySelector('.wa-launcher-surface').querySelector('canvas');
      const appCanvas = document.querySelector('.wa-app-surface').querySelector('canvas');
      switch (step) {
        case 'screenshot-home': case 'screenshot-allapps': case 'screenshot-app': case 'screenshot-settings': {
          const snapshot = control.snapshot();
          screenshots.push({ step, ...snapshot });
          if (step === 'screenshot-app') {
            await browser.step();
            await browser.step();
            assert.equal(control.snapshot().app.frames, snapshot.app.frames, 'App changed during screenshot capture');
          }
          assert.equal(control.request.id, id);
          break;
        }
        case 'swipe-workspace': case 'scroll-settings': {
          const target = step === 'swipe-workspace' ? canvas : appCanvas;
          pointer(target, 'pointerdown', from, browser.time());
          for (let index = 1; index <= 12; ++index) {
            await browser.step();
            pointer(target, 'pointermove', { x: from.x + (to.x - from.x) * index / 12,
              y: from.y + (to.y - from.y) * index / 12 }, browser.time());
          }
          pointer(target, 'pointerup', to, browser.time());
          break;
        }
        case 'open-allapps': document.querySelector('[data-nav="all-apps"]').click(); break;
        case 'focus-search': case 'launch-settings': case 'open-settings-page': case 'launch-cube': case 'return-home':
        case 'systemui-back': case 'systemui-home': case 'systemui-recents': {
          const target = step === 'open-settings-page' ? appCanvas : canvas;
          pointer(target, 'pointerdown', point, browser.time());
          await browser.step();
          pointer(target, 'pointerup', point, browser.time());
          break;
        }
        case 'type-search': {
          const editor = document.activeElement;
          assert.equal(editor.attributes.get('aria-label'), 'Launcher search');
          fire(editor, 'compositionstart', { data: '', timeStamp: browser.time() });
          fire(editor, 'compositionupdate', { data: 'Cu', timeStamp: browser.time() });
          await browser.step();
          fire(editor, 'compositionend', { data: text, timeStamp: browser.time() });
          fire(editor, 'input', { data: text, inputType: 'insertCompositionText', timeStamp: browser.time() });
          break;
        }
        default: assert.fail(step);
      }
      assert(control.acknowledge(id));
    }
    assert(globalThis.__waM9LauncherResult, 'Page did not publish its final result');
    const report = await journey;
    assert.equal(report.ok, true, report.error);
    assert.equal(report.roboto_font_loaded, true);
    assert.equal(fontLoads, 1, 'Launcher and foreground scenes share the loaded face');
    assert.deepEqual(steps, ['screenshot-home', 'swipe-workspace', 'open-allapps', 'systemui-back', 'open-allapps',
      'systemui-home', 'systemui-recents', 'launch-settings', 'screenshot-settings',
      'open-settings-page', 'systemui-back', 'open-settings-page', 'open-settings-page', 'systemui-back',
      'systemui-back', 'scroll-settings',
      'systemui-home', 'open-allapps', 'focus-search', 'type-search', 'screenshot-allapps',
      'launch-cube', 'screenshot-app', 'return-home']);
    assert.deepEqual(screenshots.map(({ phase }) => phase), ['launcher', 'app', 'launcher', 'app']);
    assert.deepEqual(screenshots.map(({ state }) => state.searchQuery), ['', '', 'Cube', 'Cube']);
    assert.equal(report.frames, 120);
    assert(Math.abs(report.avg_fps - 60) < 1e-7);
    assert(report.p95_frame_ms >= 16 && report.p95_frame_ms < 17 && report.avg_wasm_tick_ms > 0);
    assert(report.distinct_colors >= 40 && report.atlas_hits > 100 && report.atlas_rasterizations > 0);
    assert.equal(report.backend, 'webgl2');
    assert.match(report.fallback_reason, /WebGPU is unavailable/);
    assert.equal(report.search_query, 'Cube');
    assert.equal(report.launcher_upstream, true);
    assert.equal(report.launcher_dex_count, 4);
    assert.equal(report.launcher_class_count, 37050);
    assert.equal(report.launcher_sources, 879);
    assert.equal(report.system_ui_mounted, true);
    assert.equal(report.system_ui_class, 'com.android.systemui.statusbar.phone.PhoneStatusBarView');
    assert.equal(report.system_ui_navigation, true);
    assert.equal(report.settings.activity, 'com.android.settings.homepage.SettingsHomepageActivity');
    assert.equal(report.settings_installed_apps, 6);
    assert.equal(report.settings_display_opened, true);
    assert.equal(report.settings_nested_back, true);
    assert.equal(report.settings_back_to_homepage, true);
    assert.equal(report.settings_returned_home, true);
    assert(report.cube_frames >= 10);
    assert.equal(report.cube_tier0_fallbacks, 0);
    assert.equal(report.cube.audio_frames, 140);
    assert.equal(report.return_home.frames, 30);
    assert.deepEqual(report.page_errors, []);
    assert.deepEqual(fake.calls.filter(([call]) => ['resources', 'framework', 'fallback-framework'].includes(call)),
      [['resources'], ['framework'], ['fallback-framework']]);
    assert.deepEqual(fake.events.filter(event => event.kind === 3).map(event => event.text), ['', 'Cu', 'Cube']);
    assert(fake.events.some(event => event.action === 2 && event.dx < 0 && event.vx < -100));
    assert.deepEqual(fake.calls.filter(([call]) => call === 'install').map(([, name]) => name),
      [cubeName, ...systemAppNames]);
    const [foreground] = fake.foregrounds;
    assert.notEqual(foreground.module, fake.module);
    assert.deepEqual(foreground.calls.filter(([call]) => call === 'catalog').map(([, name]) => name),
      [cubeName, ...systemAppNames.filter(name => name !== settingsName)]);
    assert.deepEqual(foreground.calls.filter(([call]) => call === 'app-back'),
      [['app-back', 'Apps'], ['app-back', 'Dark theme'], ['app-back', 'Display']]);
    assert.deepEqual(foreground.calls.at(-1), ['app-destroy']);
    assert.equal(foreground.allocations.size, 0);
    assert(browser.workers[0].didShutdown && browser.workers[0].terminated);
  } finally {
    await globalThis.__waM9Launcher?.close();
    delete globalThis.__waM9Launcher;
    delete globalThis.__waM9LauncherResult;
    browser.close();
  }
  assert.equal(fake.allocations.size, 0);
});

test('selects the upstream gestural layout through the launcher ABI after mounting SystemUI', async () => {
  const document = documentFrom(e2eHtml), browser = installBrowser(document);
  const fake = mockLauncherWasm();
  const host = new LauncherHost({ ...fake.options, canvas: document.querySelector('canvas'),
    appSurface: document.querySelector('.wa-app-surface'), gesturalNavigation: true });
  try {
    await host.start();
    await browser.step();
    assert.deepEqual(fake.calls.slice(-4), [['systemui'], ['stage-apk'], ['boot'], ['gestural', 1]]);
    assert.equal(host.state().systemUiMounted, true);
    assert.equal(host.state().systemUiGestural, true);
    assert.deepEqual(host.state().systemUiButtons, { back: null, home: null, recents: null });
  } finally {
    await host.close();
    browser.close();
  }
  assert.equal(fake.allocations.size, 0);
});

test('returns from all six foreground apps and releases isolated sessions and input', async () => {
  const document = documentFrom(e2eHtml), browser = installBrowser(document);
  const fake = mockLauncherWasm(), errors = [];
  const appSurface = document.querySelector('.wa-app-surface');
  let viewport;
  const host = new LauncherHost({ ...fake.options, canvas: document.querySelector('canvas'), appSurface,
    viewport: () => viewport, onError: error => errors.push(error) });
  const tap = async point => {
    pointer(host.canvas, 'pointerdown', point, browser.time());
    await browser.step();
    pointer(host.canvas, 'pointerup', point, browser.time());
    await browser.step();
  };
  try {
    await browser.ready();
    await host.start();
    await browser.step();
    for (const id of [4, 9, 10, 11, 12, 3]) {
      const { label, package: pkg } = launchers.get(id);
      const target = host.labels().find(entry => entry.text === label);
      assert(target, label);
      await tap(target);
      for (let frame = 0; frame < 12 && host.phase !== 'app'; ++frame) await browser.step();
      assert.equal(host.phase, 'app');
      assert.equal(host.activeLaunch.package, pkg);
      const foreground = id === 3 ? undefined : fake.foregrounds.at(-1);
      if (foreground) {
        assert.equal(host.app.catalogPackages, 6);
        assert.equal(host.app.wasmLinearBytes, 268435456);
      }
      const canvas = appSurface.querySelector('canvas');
      if (id === 4) {
        const now = performance.now;
        try {
          performance.now = () => browser.time() - 100;
          viewport = { width: 448, height: 896 };
          await browser.step();
          await browser.step();
          assert.equal(host.phase, 'app');
          assert(foreground.calls.some(([name, width]) => name === 'resize' && width === 448));
        } finally {
          viewport = undefined;
          performance.now = now;
          await browser.step();
        }
        const tick = foreground.module._wa_system_app_tick;
        let publishes = 0;
        foreground.module._wa_system_app_tick = time => {
          ++publishes;
          if (publishes === 1) return -16;
          if (publishes === 2) return 0;
          return tick(time);
        };
        try {
          await browser.step();
          const rect = canvas.getBoundingClientRect();
          const point = { x: rect.left + 48, y: rect.top + 36 };
          pointer(canvas, 'pointerdown', point, browser.time());
          pointer(canvas, 'pointerup', point, browser.time());
          await browser.step();
          assert.equal(host.app.imeFocused, undefined, 'Publishing the pending frame skips input');
          await browser.step();
          assert.equal(host.app.imeFocused, true);
          assert.equal(document.activeElement.attributes.get('aria-label'), 'Android text input');
        } finally {
          foreground.module._wa_system_app_tick = tick;
        }
        await tap(host.state().systemUiButtons.back);
        await browser.step();
        assert.equal(host.phase, 'app', 'First Back closes the active Settings search');
      }
      const button = id === 4 ? 'back' : 'home';
      const before = host.state();
      await tap(before.systemUiButtons[button]);
      assert.equal(host.phase, 'launcher');
      assert.equal(host.state().systemUiKeyEvents, before.systemUiKeyEvents + 2);
      assert.equal(host.activeLaunch, undefined);
      assert.equal(appSurface.children.length, 0);
      assert.equal(fire(canvas, 'wheel', { deltaY: 1, clientX: 3, clientY: 3 }).defaultPrevented, false);
      if (foreground) {
        assert.equal(foreground.module._wa_system_app_sf_ctx(), 0);
        assert.equal(foreground.allocations.size, 0);
        assert.deepEqual(foreground.calls.at(-1), ['app-destroy']);
        if (id === 4) assert.deepEqual(foreground.calls.at(-2), ['app-back', undefined]);
      }
    }
    assert.equal(new Set(fake.foregrounds.map(({ module }) => module)).size, 5);
    assert(browser.workers.length > 0 && browser.workers.every(worker => worker.didShutdown && worker.terminated));
    assert.deepEqual(errors, []);
  } finally {
    await host.close();
    browser.close();
  }
  assert.equal(fake.allocations.size, 0);
});

test('uses WebGPU first, paces a 120 Hz display at 60 FPS, and rebinds input after GPU loss', async () => {
  const document = documentFrom(e2eHtml), browser = installBrowser(document, { webgpu: true });
  const fake = mockLauncherWasm(), errors = [];
  const original = document.querySelector('canvas');
  const host = new LauncherHost({ ...fake.options, canvas: original, appSurface: document.querySelector('.wa-app-surface'),
    onError: error => errors.push(error) });
  try {
    await host.start();
    for (let frame = 0; frame < 240; ++frame) await browser.step(1000 / 120);
    assert.equal(host.frames, 120);
    assert.equal(host.stats().backend, 'webgpu');
    assert(Math.abs(host.stats().avg_fps - 60) < 1e-7);
    assert((await host.pixels()).distinct_colors >= 40);
    browser.gpu.lose();
    await browser.flush();
    assert.notEqual(host.canvas, original);
    assert.equal(host.stats().backend, 'webgl2');
    assert.equal(host.stats().fallback_reason, 'Mock GPU device loss');
    fire(host.canvas, 'keydown', { code: 'Home', key: 'Home', timeStamp: browser.time() });
    fire(host.canvas, 'keyup', { code: 'Home', key: 'Home', timeStamp: browser.time() });
    await browser.step();
    assert.deepEqual(fake.events.map(({ kind, key, action }) => [kind, key, action]), [[2, 3, 0], [2, 3, 1]]);
    assert.deepEqual(errors, []);
  } finally {
    await host.close();
    browser.close();
  }
  assert.equal(fake.allocations.size, 0);
});

test('shell installs a hybrid APK, composes CJK, switches locale and recovers from a cube worker failure', async () => {
  const document = documentFrom(shellHtml), browser = installBrowser(document);
  const fake = mockLauncherWasm();
  const root = document.querySelector('#launcher-playground');
  root.hidden = false;
  const device = root.querySelector('.wa-device');
  const canvas = root.querySelector('canvas');
  const { host, ready, close } = mountLauncherPlayground(root, fake.options);
  const tap = (x, y) => {
    pointer(host.canvas, 'pointerdown', { x, y }, browser.time());
    pointer(host.canvas, 'pointerup', { x, y }, browser.time() + 1);
  };
  try {
    await browser.ready();
    await ready;
    await browser.step();
    assert.equal(root.querySelector('[data-stat="system"]').textContent,
      'Launcher3 (879 upstream sources) + upstream SystemUI');
    root.querySelector('#launcher-form').click();
    assert.equal(device.dataset.form, 'phone');
    canvas.rect = { left: 0, top: 0, width: 448, height: 896 };
    await browser.step();
    assert.deepEqual(fake.calls.at(-1), ['resize', 448, 896, 160]);
    const dataTransfer = { types: ['Files'], files: [{ name: '新应用.apk', arrayBuffer: async () => Uint8Array.of(5, 251).buffer }] };
    assert(fire(device, 'dragover', { dataTransfer }).defaultPrevented);
    assert.equal(device.dataset.dragging, 'true');
    assert(fire(device, 'drop', { dataTransfer }).defaultPrevented);
    await browser.flush();
    await browser.step();
    assert.equal(host.state().installedApps, 7);
    assert(host.labels().some(({ text }) => text === 'Extra'));
    assert.equal(root.querySelector('.wa-status').textContent, 'Installed 新应用.apk');

    const allApps = root.querySelector('[data-nav="all-apps"]');
    allApps.click();
    await browser.step();
    assert.equal(host.state().drawerOpen, true);
    tap(55, 95);
    const editor = host.editor;
    assert.equal(document.activeElement, editor);
    fire(editor, 'compositionstart', { data: '', timeStamp: browser.time() });
    fire(editor, 'compositionupdate', { data: '桌面', timeStamp: browser.time() + 1 });
    fire(editor, 'input', { data: '桌面', isComposing: true, timeStamp: browser.time() + 2 });
    fire(editor, 'compositionend', { data: '桌面搜索', timeStamp: browser.time() + 3 });
    fire(editor, 'input', { data: '桌面搜索', inputType: 'insertCompositionText', timeStamp: browser.time() + 4 });
    fire(canvas, 'wheel', { deltaX: 0, deltaY: 2, deltaMode: 1, timeStamp: browser.time(), clientX: 100, clientY: 250 });
    await browser.step();
    assert.equal(host.state().searchQuery, '桌面搜索');
    assert.deepEqual(fake.events.filter(event => event.kind === 3).map(event => [event.action, event.text]),
      [[1, ''], [1, '桌面'], [2, '桌面搜索']]);
    assert(fake.events.some(event => event.action === 8 && event.dy === 32));
    fire(editor, 'keyup', { code: 'Escape', key: 'Escape', timeStamp: browser.time() });
    await browser.step();
    assert(!host.state().drawerOpen);
    root.querySelector('[data-nav="back"]').click();
    assert.deepEqual(fake.calls.at(-1), ['back']);

    allApps.click();
    await browser.step();
    tap(55, 95);
    fire(host.editor, 'input', { data: 'Extra', inputType: 'insertText', timeStamp: browser.time() });
    await browser.step();
    tap(100, 175);
    await browser.step();
    for (let index = 0; index < 12; ++index) await browser.step();
    assert.equal(device.dataset.phase, 'app');
    assert.equal(host.activeLaunch.package, 'org.test.extra');
    assert.equal(host.app.package, 'org.test.extra');
    assert.equal(browser.workers.length, 0);
    root.querySelector('[data-nav="back"]').click();
    assert.equal(host.phase, 'launcher');
    assert.deepEqual(fake.calls.slice(-3), [['pause'], ['resume'], ['home']]);
    await browser.step();

    const { x, y } = host.state().systemUiButtons.recents;
    tap(x, y);
    await browser.step();
    assert.equal(root.querySelector('.wa-recents').hidden, false);
    assert.equal(root.querySelector('#launcher-recent-app').textContent, 'Extra');
    root.querySelector('[data-nav="recents"]').click();
    assert.equal(root.querySelector('.wa-recents').hidden, true);
    allApps.click();
    await browser.step();
    const cube = host.labels().find(({ text }) => text === launchers.get(3).label);
    assert(cube, 'Missing legacy cube label');
    browser.failNextOpen = true;
    tap(cube.x, cube.y);
    for (let index = 0; index < 12; ++index) await browser.step();
    assert.equal(host.phase, 'launcher');
    assert.match(root.querySelector('.wa-status').textContent, /Cannot load fixture APK/);
    assert(browser.workers.length > 0 && browser.workers.every(worker => worker.didShutdown && worker.terminated));

    root.querySelector('#launcher-locale').click();
    await browser.flush();
    await browser.step();
    assert.notEqual(host.canvas, canvas);
    assert.equal(host.locale, 'zh-CN');
    assert.equal(host.state().installedApps, 7);
    allApps.click();
    await browser.step();
    assert(host.labels().some(({ text }) => text === '搜索应用'));
  } finally {
    await close();
    browser.close();
  }
  assert.equal(fake.allocations.size, 0);
});
