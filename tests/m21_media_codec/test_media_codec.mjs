import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import { basename, resolve } from 'node:path';
import { pathToFileURL } from 'node:url';
import { setImmediate } from 'node:timers/promises';

import { bootForegroundActivity } from '../../web/launcher/foreground_java_apk.mjs';
import { sceneLabels } from '../../web/launcher/scene_labels.mjs';
import { checkedRecordSize, Flag, FramePacket, Memory, Op, Surface } from '../../web/surfaceflinger/abi.mjs';
import { MediaCodecBridge } from '../../web/surfaceflinger/mediacodec_bridge.mjs';
import { Matrix } from '../m9_launcher3_chrome_e2e/mock_browser.mjs';

globalThis.DOMMatrix ??= Matrix;

const [modulePath, frameworkPath, fallbackPath, resourcesPath, arm64Path, arm32Path] = process.argv.slice(2);
const [frameworkDex, fallbackDex, resources, arm64, arm32, wasmBinary] = await Promise.all(
  [frameworkPath, fallbackPath, resourcesPath, arm64Path, arm32Path, modulePath.replace(/\.mjs$/, '.wasm')]
    .map(path => readFile(path)));
const { default: createModule } = await import(pathToFileURL(resolve(modulePath)));
const module = await createModule({ wasmBinary });
const memory = new Memory(module);

function videoLayer(scene) {
  const pointer = module._wa_sf_frame_acquire(scene);
  assert(pointer);
  try {
    const packet = new FramePacket(memory).read(pointer);
    for (let i = 0; i < packet.count; ++i) {
      const p = packet.layer(i);
      if (memory.u32(p + 80) !== Surface.VIDEO) continue;
      assert(memory.u32(p + 76) & Flag.INLINE_VIDEO);
      const id = memory.u32(p + 84);
      const parentId = memory.u32(p + 4);
      const parent = Array.from({ length: packet.count }, (_, index) => packet.layer(index))
        .find(layer => memory.u32(layer) === parentId);
      assert(parent && memory.u32(parent + 80) === Surface.DISPLAY_LIST, 'Video belongs to a display list');
      const start = packet.list(parent);
      const end = start + memory.u32(parent + 92);
      let drewVideo = false;
      for (let offset = start; offset < end; offset += checkedRecordSize(memory, offset, end)) {
        const op = memory.u16(offset);
        if (op === Op.VIDEO && memory.u32(offset + 4) === id) drewVideo = true;
        if (drewVideo && op === Op.TEXT) {
          const label = memory.utf8(offset + memory.u32(offset + 4), memory.u32(offset + 8));
          if (label === 'VIDEO' || label === 'VIDEO OVERLAY') return id;
        }
      }
      assert.fail('The display list must draw the overlay above its video');
    }
  } finally {
    module._wa_sf_frame_release(scene, pointer);
  }
  return 0;
}

async function run(suffix, hevc, record, apk, path) {
  const activity = 'com.wasmandroid.video.MediaActivity' + suffix;
  const { abi } = bootForegroundActivity(module, {
    assets: { frameworkDex, fallbackDex, resources }, size: { width: 480, height: 480, densityDpi: 160 },
    locale: 'en-US', source: apk, launch: { package: 'com.wasmandroid.video', activity, apkName: basename(path) },
  });
  const scene = abi.scene;
  const configs = [];
  let released = 0;
  class Decoder {
    static async isConfigSupported(config) {
      assert.match(config.codec, hevc ? /^hvc1\./ : /^avc1\./);
      assert.equal(config.hardwareAcceleration, 'prefer-hardware');
      assert.equal(config.description?.[0], record ? 1 : undefined);
      return { supported: true, config };
    }
    constructor({ output }) {
      this.output = output;
      this.state = 'unconfigured';
      this.decodeQueueSize = 0;
    }
    configure(config) {
      configs.push(config.codec);
      this.state = 'configured';
    }
    decode(chunk) {
      if (chunk.type === 'key') {
        const { data } = chunk;
        if (record) {
          const length = new DataView(data.buffer, data.byteOffset).getUint32(0);
          assert(length > 1 && length <= data.length - 4, 'Annex B was converted to length-prefixed data');
        } else {
          assert.deepEqual([...data.subarray(0, 4)], [0, 0, 0, 1]);
          assert.equal(hevc ? (data[4] >>> 1) & 63 : data[4] & 31, hevc ? 32 : 7,
            'VPS/SPS/PPS were prepended to an Annex B key frame');
        }
      }
      this.output({ timestamp: chunk.timestamp, displayWidth: 1280, displayHeight: 720,
        close() { ++released; } });
    }
    async flush() {}
    close() { this.state = 'closed'; }
  }
  const bridge = new MediaCodecBridge(memory, module._wa_sf_codec_requests(scene), module._wa_sf_codec_events(scene),
    { VideoDecoder: Decoder, EncodedVideoChunk: class { constructor(value) { Object.assign(this, value); } } });
  const rebind = suffix === '$Rebind';
  const control = suffix === '$SurfaceControlHandoff';
  const extra = rebind ? 36 : control ? 18 : 0;
  let drewRebind = false;
  try {
    for (let i = 1; i <= (rebind ? 245 : 205 + extra); ++i) {
      abi.tick(i * 1000 / 60);
      bridge.pump();
      await setImmediate();
      bridge.pump();
      if (suffix.startsWith('$Async')) abi.pumpWorkers();
      if (rebind && configs.length === 1 && bridge.telemetry.presented >= 8 && !drewRebind) {
        assert(bridge.latest(videoLayer(scene))?.frame,
          'A rebind during background drawing must reach the next display list');
        drewRebind = true;
      }
    }
    assert(!rebind || drewRebind, 'Checked the TextureView handoff before flush');
    const id = videoLayer(scene);
    const labels = sceneLabels(module, scene).map(label => label.text);
    assert(id && bridge.latest(id)?.frame, JSON.stringify({ id, labels, ...bridge.telemetry, activity }));
    assert(labels.includes('Playback complete'), labels.join(', '));
    assert.deepEqual(bridge.telemetry, {
      configured: 2, decoded: 186 + extra, presented: 184 + extra, unsupported: 0, errors: 0,
    });
    assert.equal(released, 185 + extra);
    console.log(JSON.stringify({ activity, apk: basename(path), config: configs[0], layer: id, ...bridge.telemetry }));
  } finally {
    bridge.dispose();
    abi.dispose();
  }
  assert.equal(released, 186 + extra, 'All VideoFrames were closed');
}

await run('', false, false, arm64, arm64Path);
await run('$JavaHevc', true, true, arm64, arm64Path);
await run('$AsyncAvc', false, false, arm64, arm64Path);
await run('$AsyncHevc', true, true, arm64, arm64Path);
await run('$Rebind', false, false, arm64, arm64Path);
await run('$SurfaceControlHandoff', false, false, arm64, arm64Path);
for (const [apk, path] of [[arm64, arm64Path], [arm32, arm32Path]]) {
  await run('$NdkAvc', false, true, apk, path);
  await run('$NdkHevc', true, false, apk, path);
}
