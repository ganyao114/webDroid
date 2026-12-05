import assert from 'node:assert/strict';
import { copyFile, cp, mkdir, mkdtemp, rm, writeFile } from 'node:fs/promises';
import { join, resolve } from 'node:path';
import { setTimeout as delay } from 'node:timers/promises';
import { parseArgs } from 'node:util';
import { launchChrome } from '../../tools/chrome_harness/cdp_client.mjs';
import { startServer, WORKTREE } from '../../tools/chrome_harness/serve.mjs';
import { aospRobotoFile } from '../../web/surfaceflinger/atlas_cache.mjs';

const { values } = parseArgs({ options: {
  'wasm-build': { type: 'string' }, chrome: { type: 'string' }, headed: { type: 'boolean' }, case: { type: 'string' },
} });
const build = resolve(values['wasm-build'] ?? join(WORKTREE, 'build-wasm'));
const output = resolve(process.env.WA_REPORT_DIR ?? build);
await mkdir(output, { recursive: true });
const root = await mkdtemp(join(output, 'm21-browser-'));
const system = join(build, 'runtime/android_system');
const cases = ['', '$JavaHevc', '$NdkAvc', '$NdkHevc', '$AsyncAvc', '$AsyncHevc', '$Rebind', '$DisplayHandoff',
  '$SurfaceControlHandoff'];
const audioProbe = '$NativeAudioProbe';
assert(values.case === undefined || values.case === audioProbe || cases.includes(values.case));
let browser, server;

try {
  await mkdir(join(root, 'build/fonts'), { recursive: true });
  await Promise.all([
    cp(join(WORKTREE, 'web'), join(root, 'web'), { recursive: true }),
    copyFile(new URL('./browser.html', import.meta.url), join(root, 'index.html')),
    ...['android_system_large.mjs', 'android_system_large.wasm'].map(name =>
      copyFile(join(build, name), join(root, 'build', name))),
    ...['aosp17_upstream_framework.jar', 'framework-res-upstream.apk'].map(name =>
      copyFile(join(system, 'upstream-framework', name), join(root, 'build', name))),
    copyFile(join(system, 'aosp17-ui/aosp17_framework_core.dex'), join(root, 'build/aosp17_framework_core.dex')),
    copyFile(join(build, 'tests/m21_media_codec/media-arm64-v8a.apk'), join(root, 'build/media-arm64-v8a.apk')),
    copyFile(join(WORKTREE, 'third_party/aosp17/external/roboto-fonts/font/3.005', aospRobotoFile),
      join(root, 'build/fonts', aospRobotoFile)),
  ]);
  server = await startServer({ root });
  browser = await launchChrome({ buildDir: root, chromePath: values.chrome, headless: !values.headed });
  const { cdp } = browser;
  const { product: chrome } = await cdp.send('Browser.getVersion');
  assert.match(chrome, /^(?:Headless)?Chrome\/158\./);
  const { targetId } = await cdp.send('Target.createTarget', { url: 'about:blank' });
  const { sessionId } = await cdp.send('Target.attachToTarget', { targetId, flatten: true });
  const send = (method, params = {}) => cdp.send(method, params, sessionId);
  const evaluate = async (expression, target = sessionId) => {
    const { result, exceptionDetails } = await cdp.send('Runtime.evaluate', {
      expression, returnByValue: true, awaitPromise: true,
    }, target);
    if (exceptionDetails) throw new Error(exceptionDetails.exception?.description ?? exceptionDetails.text);
    return result.value;
  };
  const waitFor = async (description, test, timeout = 60_000) => {
    const deadline = performance.now() + timeout;
    while (performance.now() < deadline) {
      const report = await evaluate(`({
        stats: globalThis.mediaTest?.stats(), errors: globalThis.mediaTestErrors ?? [],
        labels: globalThis.mediaTest?.labels(),
      })`);
      assert.deepEqual(report.errors, [], description);
      if (test(report)) return report;
      await delay(25);
    }
    throw new Error(`Timed out waiting for ${description}: ${JSON.stringify(await evaluate(
      '({ stats: globalThis.mediaTest?.stats(), labels: globalThis.mediaTest?.labels(), errors: globalThis.mediaTestErrors })'
    ))}`);
  };
  async function click(x, y) {
    for (const type of ['mousePressed', 'mouseReleased'])
      await send('Input.dispatchMouseEvent', { type, button: 'left', clickCount: 1, x, y });
  }
  const appWorkerUrl = /\/web\/(?:launcher\/foreground_worker|surfaceflinger\/compositor_worker)\.mjs$/;
  const fixtureWorkers = async () => {
    const { targetInfos } = await cdp.send('Target.getTargets', { filter: [{ type: 'worker' }] });
    return targetInfos.filter(({ url }) => url.startsWith(`${server.origin}/`) ||
      url.startsWith(`blob:${server.origin}/`));
  };
  let compositorSession, compositorTiming;
  cdp.on('Target.attachedToTarget', ({ sessionId: child, targetInfo }, parent) => {
    if (parent === sessionId && targetInfo.type === 'worker' &&
        targetInfo.url.endsWith('/web/surfaceflinger/compositor_worker.mjs')) {
      compositorSession = child;
      compositorTiming = cdp.send('Runtime.enable', {}, child).then(() =>
        evaluate('void (globalThis.waCompositorVideoTiming = [])', child));
      void compositorTiming.catch(() => {});
    }
  });
  cdp.on('Target.detachedFromTarget', ({ sessionId: child }) => {
    if (child === compositorSession) compositorSession = undefined;
  });
  await send('Page.enable');
  await send('Target.setAutoAttach', { autoAttach: true, waitForDebuggerOnStart: false, flatten: true,
    filter: [{ type: 'worker' }] });
  await send('Emulation.setDeviceMetricsOverride', { width: 480, height: 480, deviceScaleFactor: 1, mobile: false });

  for (const suffix of values.case === audioProbe ? [] : values.case === undefined ? cases : [values.case]) {
    const name = suffix.slice(1) || 'JavaAvc';
    const ndk = suffix.startsWith('$Ndk');
    const rebind = suffix === '$Rebind';
    const displayHandoff = suffix === '$DisplayHandoff';
    const controlHandoff = suffix === '$SurfaceControlHandoff';
    const trace = new Map();
    const collect = ({ value }) => {
      for (const event of value) {
        if (/VideoToolbox|MojoVideoDecoder|FFmpegVideoDecoder/.test(event.name))
          trace.set(event.name, (trace.get(event.name) ?? 0) + 1);
      }
    };
    cdp.on('Tracing.dataCollected', collect);
    await cdp.send('Tracing.start', { categories: 'media', transferMode: 'ReportEvents' }, undefined, 45_000);
    await send('Page.navigate', { url: `${server.origin}/?case=${encodeURIComponent(suffix)}` });
    await waitFor('foreground worker WebGPU', ({ stats }) => stats?.backend === 'webgpu');
    assert(compositorSession, 'Expected a compositor worker session');
    await compositorTiming;
    if (rebind) {
      await waitFor('TextureView video after a background rebind', ({ stats }) => {
        assert((stats?.configured ?? 0) <= 1,
          'The display list must show the rebound stream before flush');
        return stats?.videoUploads >= 12;
      });
    }
    if (displayHandoff) {
      await waitFor('surface handoff after normalizing a view offset with system display metrics',
        ({ stats }) => stats?.videoUploads >= 4, 15_000);
    }
    if (controlHandoff) {
      await waitFor('video on the reparented SurfaceControl before flush', ({ stats }) => {
        assert((stats?.configured ?? 0) <= 1, 'Reparenting must show the existing decoder stream');
        return stats?.videoUploads >= 3;
      });
    }
    const muted = await waitFor('muted video and advancing PCM before any gesture', ({ stats }) =>
      stats?.presented >= 30 && stats.videoUploads >= 30 && stats.audio_frames >= 4800);
    assert.equal(await evaluate('navigator.userActivation.hasBeenActive'), false);
    assert.equal(muted.stats.audio_state, undefined);
    await click(12, 16);
    const done = await waitFor('codec EOS and 48 kHz audio', ({ labels, stats }) =>
      labels?.some(({ text }) => text === 'Playback complete') &&
      stats.audio_frames - muted.stats.audio_frames >= 48000 && stats.audio_state === 'running');
    // Measure from presentation timestamps so CDP polling and message coalescing cannot skew the window.
    const samples = await evaluate('globalThis.waCompositorVideoTiming', compositorSession);
    const uploads = samples.filter(([, count], i) => i && count > samples[i - 1][1]);
    const firstUpload = uploads.findIndex(([, count]) => count >= 30);
    const start = uploads[firstUpload];
    const end = start && uploads.find(([, count]) => count >= start[1] + 108);
    assert(end, 'Expected 108 more video uploads after the first 30');
    const videoFps = (end[1] - start[1]) * 1000 / (end[0] - start[0]);
    assert(videoFps >= 54 && videoFps <= 66, `${name} video presentation ${videoFps.toFixed(2)} FPS`);
    const videoIntervals = [];
    let previous = start;
    for (const upload of uploads.slice(firstUpload + 1)) {
      if (upload[1] > end[1]) break;
      assert.equal(upload[1] - previous[1], 1, 'Only one video frame may advance per compositor vsync');
      videoIntervals.push(upload[0] - previous[0]);
      previous = upload;
    }
    videoIntervals.sort((a, b) => a - b);
    const videoIntervalMs = { p50: videoIntervals[Math.ceil(videoIntervals.length * .50) - 1],
      p95: videoIntervals[Math.ceil(videoIntervals.length * .95) - 1], max: videoIntervals.at(-1) };
    assert(videoIntervalMs.p95 <= 35, `${name} video upload interval p95 was ${videoIntervalMs.p95} ms`);
    assert.equal(done.stats.backend, 'webgpu');
    assert.equal(done.stats.compositorWorker, true);
    assert.equal(done.stats.configured, 2);
    assert.equal(done.stats.errors, 0);
    assert.equal(done.stats.unsupported, 0);
    assert.equal(done.stats.videoPresentationDrops, 0, `${name} discarded a queued frame during playback`);
    assert.equal(done.stats.audio_error, undefined);
    assert.equal(done.stats.audio_sample_rate, 48000);
    const { decoded, presented, videoUploads } = done.stats;
    const extra = rebind ? 36 : controlHandoff ? 18 : 0;
    assert(decoded >= 186 + extra + (displayHandoff ? 2 : 0) &&
      presented >= 184 + extra && videoUploads >= 177 + (rebind ? extra : 0),
      `${name} decoded ${decoded}, released for display ${presented}, uploaded ${videoUploads}`);
    if (name === 'JavaAvc') {
      // UI changes can redraw one retained VideoToolbox frame in several GPU submissions.
      const replayed = await evaluate(`(async () => {
        const { TextureSources, TextureUpdate } = await import(new URL('./display_list.mjs', self.location.href));
        const refresh = TextureSources.prototype.refresh;
        let redraws = 0;
        TextureSources.prototype.refresh = function () {
          const update = refresh.call(this);
          if (update !== TextureUpdate.UNCHANGED || !this.videoRefs.size) return update;
          ++redraws;
          return TextureUpdate.IMAGE;
        };
        try {
          for (let i = 0; i < 6; ++i) await new Promise(resolve => requestAnimationFrame(resolve));
          return redraws;
        } finally {
          TextureSources.prototype.refresh = refresh;
        }
      })()`, compositorSession);
      assert(replayed >= 2, 'Expected repeated submissions of a retained VideoFrame');
      await waitFor('redrawn retained video', ({ stats }) => stats?.drawnFrames >= done.stats.drawnFrames + 2);
    }
    const screenshot = await send('Page.captureScreenshot', { format: 'png', fromSurface: true });
    const pixels = await evaluate(`(async () => {
      const img = await createImageBitmap(await (await fetch('data:image/png;base64,${screenshot.data}')).blob());
      const canvas = new OffscreenCanvas(img.width, img.height);
      const ctx = canvas.getContext('2d');
      ctx.drawImage(img, 0, 0);
      const at = (x, y) => Array.from(ctx.getImageData(x, y, 1, 1).data);
      return { red: at(120, ${ndk ? 112 : 89}), green: at(${ndk ? 216 : 120},
        ${ndk ? 110 : 222}), overlay: at(173, 170),
        outside: at(40, 55), width: img.width, height: img.height };
    })()`);
    assert(pixels.red[0] > 170 && pixels.red[1] < 50 && pixels.red[2] < 50, JSON.stringify(pixels));
    assert(pixels.green[1] > 75 && pixels.green[0] < 50 && pixels.green[2] < 50, JSON.stringify(pixels));
    assert(pixels.overlay[2] > 220 && pixels.overlay[0] < 70, JSON.stringify(pixels));
    assert(pixels.outside.slice(0, 3).every(channel => channel < 45), JSON.stringify(pixels));

    const finished = new Promise(resolve => cdp.once('Tracing.tracingComplete', resolve));
    await cdp.send('Tracing.end');
    await finished;
    cdp.off('Tracing.dataCollected', collect);
    if (process.platform === 'darwin') {
      assert(trace.get('VideoToolboxVideoDecoder') > 0, 'Chrome must use the VideoToolbox decoder');
    }
    const stop = done.labels.find(({ text }) => text.toLowerCase() === 'stop video');
    assert(stop, JSON.stringify(done.labels));
    await click(stop.x, stop.y);
    await waitFor('stop and release', ({ labels }) => labels?.some(({ text }) => text === 'Playback stopped'));
    assert.equal((await fixtureWorkers()).filter(({ url }) => appWorkerUrl.test(url)).length, 2,
      'Expected separate foreground and compositor workers');
    await evaluate('globalThis.mediaTest.close()');
    const shutdownDeadline = performance.now() + 5_000;
    let remaining = await fixtureWorkers();
    while (remaining.length && performance.now() < shutdownDeadline) {
      await delay(25);
      remaining = await fixtureWorkers();
    }
    assert.deepEqual(remaining.map(({ url }) => url), [], 'Closing the app must release all Chrome workers');
    await writeFile(join(output, `m21_${name}.png`), Buffer.from(screenshot.data, 'base64'));
    console.log(JSON.stringify({ chrome, case: name, videoFps, videoIntervalMs, pixels, workersAfterClose: remaining.length,
      decoderTrace: Object.fromEntries(trace),
      ...done.stats }));
  }
  if (values.case === undefined || values.case === audioProbe) {
    await send('Page.navigate', { url: `${server.origin}/?case=${encodeURIComponent(audioProbe)}` });
    const { stats } = await waitFor('attached worker writes PCM through concurrent allocations',
      ({ labels }) => labels?.some(({ text }) => text === 'Worker PCM passed'));
    assert(stats.nativePool?.workers.some(worker => worker.threads.AudioTrackProbe?.instructions > 0),
      'AudioTrack fixture must run on a native pool worker');
    assert(stats.gcMinorCount > 0, 'The playback probe must exercise minor GC');
    const handoffs = stats.nativePool.handoffs;
    for (const slot of ['GetByteArrayElements', 'ReleaseByteArrayElements', 'CallIntMethodV', 'CallIntMethodA']) {
      assert((handoffs[`callback:${slot}`] ?? 0) <= 4, `${slot} repeatedly handed off to the foreground`);
    }
    await evaluate('globalThis.mediaTest.close()');
    console.log(JSON.stringify({ workerAudio: 'passed', handoffs }));
  }
} finally {
  await browser?.close();
  await server?.close();
  await rm(root, { recursive: true, force: true });
}
