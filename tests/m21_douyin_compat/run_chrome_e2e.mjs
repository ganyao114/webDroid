import assert from 'node:assert/strict';
import { mkdir, writeFile } from 'node:fs/promises';
import { join, resolve } from 'node:path';
import { setTimeout as delay } from 'node:timers/promises';
import { parseArgs } from 'node:util';

import { launchChrome } from '../../tools/chrome_harness/cdp_client.mjs';
import { startServer } from '../../tools/chrome_harness/serve.mjs';
import { defaultWasmBuild, douyinPage, stageM9Browser } from '../m9_launcher3_chrome_e2e/stage_browser.mjs';

const { values } = parseArgs({ options: {
  help: { type: 'boolean', short: 'h' }, 'wasm-build': { type: 'string' }, 'host-build': { type: 'string' },
  chrome: { type: 'string' }, headed: { type: 'boolean' }, timeout: { type: 'string' },
  'screenshot-dir': { type: 'string' },
} });

const width = 480;
const height = 800;
const privacyTitles = new Set(['个人信息保护指引', '用户协议及隐私保护']);
const networkErrors = new Set(['网络错误', '当前无网络，请检查后重试']);

const hasPrivacyDialog = labels => labels.some(({ text }) => privacyTitles.has(text));

function feedText(labels) {
  return labels.filter(({ text, x, y }) => {
    const label = text.trim();
    return x < width * .78 && y > height * .65 && y < height * .93 &&
      (label.startsWith('@') || (label.length >= 5 && /\p{L}/u.test(label)));
  }).map(({ text }) => text.trim());
}

function rgbDifference(first, second) {
  assert.equal(first.length, second.length);
  let sum = 0;
  for (let i = 0; i < first.length; i += 4) {
    sum += Math.abs(first[i] - second[i]) + Math.abs(first[i + 1] - second[i + 1]) +
      Math.abs(first[i + 2] - second[i + 2]);
  }
  return sum / (first.length / 4 * 3);
}

async function run() {
  const wasmBuild = resolve(values['wasm-build'] ?? defaultWasmBuild);
  const stage = join(wasmBuild, 'launcher-browser');
  const screenshotDir = resolve(values['screenshot-dir'] ?? wasmBuild);
  const timeout = Number(values.timeout ?? 240_000);
  assert(Number.isSafeInteger(timeout) && timeout > 0, 'Invalid --timeout');
  const report = { errors: [], guestWorkerExceptions: {}, screenshots: [] };
  let server, browser, send, last, pageReady = false;
  const captureError = message => {
    const error = String(message);
    if (!report.errors.includes(error)) report.errors.push(error);
  };

  try {
    await stageM9Browser(stage, { wasmBuild, hostBuild: values['host-build'], includeDouyin: true });
    server = await startServer({ root: stage });
    browser = await launchChrome({ buildDir: wasmBuild, chromePath: values.chrome, headless: !values.headed });
    const { cdp } = browser;
    ({ product: report.chrome } = await cdp.send('Browser.getVersion'));
    assert.match(report.chrome, /^(?:Headless)?Chrome\/158\./);
    const { targetId } = await cdp.send('Target.createTarget', { url: 'about:blank' });
    const { sessionId } = await cdp.send('Target.attachToTarget', { targetId, flatten: true });
    send = (method, args = {}, commandTimeout) => cdp.send(method, args, sessionId, commandTimeout);

    const observed = new Set([sessionId]);
    const autoAttach = { autoAttach: true, waitForDebuggerOnStart: false, flatten: true,
      filter: [{ type: 'worker' }] };
    cdp.on('Target.attachedToTarget', ({ sessionId: child }, parent) => {
      if (!observed.has(parent)) return;
      observed.add(child);
      void (async () => {
        await cdp.send('Runtime.enable', {}, child);
        await cdp.send('Target.setAutoAttach', autoAttach, child);
      })().catch(error => captureError(error.message));
    });
    cdp.on('Runtime.exceptionThrown', ({ exceptionDetails }, session) => {
      if (observed.has(session)) captureError(exceptionDetails.exception?.description ?? exceptionDetails.text);
    });
    cdp.on('Runtime.consoleAPICalled', ({ type, args }, session) => {
      if (!observed.has(session)) return;
      if (type === 'error' || type === 'assert') {
        captureError(args.map(arg => arg.value ?? arg.description).join(' '));
      } else if (type === 'warning') {
        const label = 'Android stderr: Uncaught guest worker exception: ';
        for (const { value } of args) {
          if (typeof value !== 'string' || !value.startsWith(label)) continue;
          const exception = value.slice(label.length).trim();
          report.guestWorkerExceptions[exception] = (report.guestWorkerExceptions[exception] ?? 0) + 1;
        }
      }
    });
    cdp.on('Log.entryAdded', ({ entry }, session) => {
      if (observed.has(session) && entry.level === 'error') captureError(entry.text);
    });
    cdp.on('Inspector.targetCrashed', (_, session) => {
      if (observed.has(session)) captureError('Chrome target crashed');
    });
    await send('Page.enable');
    await send('Runtime.enable');
    await send('Log.enable');
    await send('Target.setAutoAttach', autoAttach);
    await send('Emulation.setDeviceMetricsOverride', { width, height, deviceScaleFactor: 1, mobile: false });
    await send('Emulation.setTouchEmulationEnabled', { enabled: true, maxTouchPoints: 1 });

    report.cold = await boot();
    const landing = await waitFor('privacy consent or the recommendation tab', snapshot => {
      const { labels } = snapshot;
      if (hasPrivacyDialog(labels)) {
        const consent = labels.findLast(({ text }) => text === '同意');
        return consent && { tap: consent, privacy: true };
      }
      const feed = labels.find(({ text, y }) => text === '推荐' && y < height * .25);
      return feed && labels.some(({ text }) => text === '首页') &&
        { tap: labels.find(({ text }) => text === '刷新') ?? feed, privacy: false };
    });
    report.privacyConsentTapped = landing.privacy;
    const inputBeforeTap = last.stats.inputEventsProcessed;
    await touch('touchStart', landing.tap);
    await touch('touchEnd');
    let lastConsentMs = landing.privacy ? last.time : -Infinity;
    const dismissConsent = async ({ labels, time }) => {
      if (!hasPrivacyDialog(labels)) return false;
      const consent = labels.findLast(({ text }) => text === '同意');
      if (consent && time - lastConsentMs >= 2000) {
        lastConsentMs = time;
        await touch('touchStart', consent);
        await touch('touchEnd');
        report.privacyConsentTapped = true;
      }
      return true;
    };
    await waitFor('recommendation tab and processed tap', ({ labels, stats }) =>
      stats?.inputEventsProcessed >= inputBeforeTap + 2 && !hasPrivacyDialog(labels), dismissConsent);

    let lastRefreshMs = last.time;
    const first = await playback('video 1', undefined, async snapshot => {
      if (await dismissConsent(snapshot)) return;
      const { labels, stats, time } = snapshot;
      if (time - lastRefreshMs < 20_000 || stats?.decoded > 0 || feedText(labels).length ||
          !labels.some(({ text }) => text === '推荐') || !labels.some(({ text }) => text === '首页')) return;
      const refresh = labels.find(({ text }) => text === '刷新');
      lastRefreshMs = time;
      report.feedRefreshes = (report.feedRefreshes ?? 0) + 1;
      if (refresh) {
        await touch('touchStart', refresh);
        await touch('touchEnd');
      } else {
        await swipe(.38, .75);
      }
    });
    report.video1 = first.metrics;
    report.screenshots.push(await save(1, first.screenshot));
    const inputBeforeSwipe = last.stats.inputEventsProcessed;
    await swipe(.78, .27);
    const second = await playback('video 2 after upward swipe', ({ labels, stats }) =>
      stats.inputEventsProcessed >= inputBeforeSwipe + 3 &&
      feedText(labels).some(text => !first.identity.includes(text)));
    report.video2 = second.metrics;
    report.swipeInputEvents = last.stats.inputEventsProcessed - inputBeforeSwipe;
    report.swipeRgbDifference = rgbDifference(first.pixels, second.pixels);
    assert(report.swipeRgbDifference >= 3, 'The swipe did not change the video viewport');
    report.screenshots.push(await save(2, second.screenshot));

    await evaluate('douyinTest.app.close()');
    report.warm = await boot();
    assert(report.warm.dexClassCacheHits > 0, 'Warm boot missed the OPFS DEX class index');
    assert(report.warm.jitCacheHits > 0, 'Warm boot missed the IndexedDB JIT cache');
    assert.deepEqual(report.errors, []);
    await evaluate('douyinTest.app.close()');
    console.log(JSON.stringify({ ...report, ok: true }, null, 2));
  } catch (error) {
    const failure = { error: error.message, lastPhase: last?.phase,
      lastLabels: last?.labels.map(label => label.text), lastMetrics: last?.stats && metrics(last.stats) };
    if (report.cold && !report.warm && report.errors.length === 0) {
      try {
        await evaluate('douyinTest.app.close()');
        report.warm = await boot();
      } catch (warmError) {
        report.warmBootError = warmError.message;
      }
    }
    console.error(JSON.stringify({ ...report, ...failure, ok: false }, null, 2));
    process.exitCode = 1;
  } finally {
    if (pageReady) await evaluate('globalThis.douyinTest?.app?.close()').catch(() => {});
    await browser?.close();
    await server?.close();
  }

  async function evaluate(expression) {
    const { result, exceptionDetails } = await send('Runtime.evaluate', {
      expression, returnByValue: true, awaitPromise: true,
    }, 45_000);
    if (exceptionDetails) throw new Error(exceptionDetails.exception?.description ?? exceptionDetails.text);
    return result.value;
  }

  async function waitFor(description, predicate, onPending) {
    const deadline = performance.now() + timeout;
    while (performance.now() < deadline) {
      last = await evaluate(`({ time: performance.now(), ready: globalThis.douyinTest?.firstFrameMs,
        phase: globalThis.douyinTest?.phase,
        isolated: crossOriginIsolated, stats: globalThis.douyinTest?.app?.stats(),
        labels: globalThis.douyinTest?.app?.labels() ?? [], errors: globalThis.douyinTest?.errors ?? [] })`);
      last.errors.forEach(captureError);
      assert.deepEqual(report.errors, [], description);
      assert(!last.stats?.finishing, 'Douyin finished running');
      const found = predicate(last);
      if (found) return found;
      await onPending?.(last);
      await delay(100);
    }
    throw new Error(`Timed out waiting for ${description}`);
  }

  async function boot() {
    const url = new URL(douyinPage, server.origin);
    const { errorText } = await send('Page.navigate', { url: url.href });
    assert(!errorText, errorText);
    pageReady = true;
    const state = await waitFor('first frame from the official APK', snapshot => snapshot.ready && snapshot.stats && snapshot);
    const { stats } = state;
    assert.equal(state.isolated, true);
    assert.equal(stats.backend, 'webgpu');
    assert.equal(stats.package, 'com.ss.android.ugc.aweme');
    assert.equal(stats.versionName, '41.3.0');
    assert.equal(stats.versionCode, 410301);
    assert.equal(stats.nativeAbi, 'arm64-v8a');
    assert.equal(stats.dexFiles, 54);
    assert.equal(stats.dexClasses, 570034);
    return { firstFrameMs: state.ready, ...metrics(stats) };
  }

  function touch(type, point) {
    return send('Input.dispatchTouchEvent', { type, touchPoints: point ? [{ x: point.x, y: point.y, id: 0 }] : [] });
  }

  async function swipe(startY, endY) {
    const x = width * .5;
    await touch('touchStart', { x, y: height * startY });
    for (let step = 1; step <= 12; ++step) {
      await delay(16);
      await touch('touchMove', { x, y: height * (startY + (endY - startY) * step / 12) });
    }
    await touch('touchEnd');
  }

  async function capture() {
    const { data } = await send('Page.captureScreenshot', { format: 'png', fromSurface: true });
    const pixels = await evaluate(`(async () => {
      const image = await createImageBitmap(await (await fetch('data:image/png;base64,${data}')).blob());
      const canvas = new OffscreenCanvas(48, 48);
      const context = canvas.getContext('2d');
      context.drawImage(image, image.width * .2, image.height * .17, image.width * .52, image.height * .53,
        0, 0, canvas.width, canvas.height);
      image.close();
      return Array.from(context.getImageData(0, 0, canvas.width, canvas.height).data);
    })()`);
    return { screenshot: Buffer.from(data, 'base64'), pixels };
  }

  async function playback(description, matches = () => true, onPending) {
    const playing = snapshot => {
      const { stats, labels } = snapshot;
      return stats?.audio_state === 'running' && stats.audio_frames > 0 &&
        labels.some(({ text }) => text === '推荐') && feedText(labels).length > 0 && matches(snapshot) &&
        !hasPrivacyDialog(labels) && !labels.some(({ text }) => networkErrors.has(text));
    };
    const start = await waitFor(description, snapshot => playing(snapshot) && snapshot, onPending);
    const firstImage = await capture();
    const end = await waitFor(`sustained playback of ${description}`, snapshot =>
      playing(snapshot) && snapshot.time - start.time >= 1200 && snapshot);
    const image = await capture();
    const elapsed = (end.time - start.time) / 1000;
    const audioFrames = end.stats.audio_frames - start.stats.audio_frames;
    const decoded = end.stats.decoded - start.stats.decoded;
    const videoUploads = end.stats.videoUploads - start.stats.videoUploads;
    const fps = (end.stats.presentedFrames - start.stats.presentedFrames) / elapsed;
    const motion = rgbDifference(firstImage.pixels, image.pixels);
    assert.equal(end.stats.audio_sample_rate, 48_000);
    assert.equal(end.stats.audio_error, undefined);
    assert.equal(end.stats.errors, 0);
    assert.equal(end.stats.input_dropped, 0);
    assert(audioFrames > 0, `No PCM consumed during ${description}`);
    assert(fps >= 50, `${description} averaged ${fps.toFixed(2)} WebGPU FPS`);
    assert((decoded > 0 && videoUploads > 0) || motion >= 3,
      `No decoded uploads or visible video motion during ${description}`);
    return { ...image, identity: feedText(end.labels), metrics: {
      fps, p95FrameMs: end.stats.p95_frame_ms, elapsed, decoded, videoUploads,
      audioFrames, sampleRate: end.stats.audio_sample_rate,
      rgbDifference: motion, freeHeadroomBytes: end.stats.freeHeadroomBytes,
    } };
  }

  async function save(number, screenshot) {
    await mkdir(screenshotDir, { recursive: true });
    const path = join(screenshotDir, `p21_douyin_feed${number}.png`);
    await writeFile(path, screenshot);
    return path;
  }
}

function metrics(stats) {
  const keys = ['bootMs', 'dexLoadMs', 'loadedDexFiles', 'loadedDexBytes', 'dexClassCacheHits',
    'dexCacheHits', 'jitCacheHits', 'jitCacheLoaded', 'bootHeapEndBytes', 'wasmLinearBytes', 'freeHeadroomBytes',
    'avg_fps', 'decoded', 'videoUploads', 'audio_frames', 'inputEventsProcessed'];
  return Object.fromEntries(keys.map(key => [key, stats[key]]));
}

if (values.help) {
  console.log(`Run the live Douyin 41.3.0 feed in Chrome 158 with WebGPU.
  node run_chrome_e2e.mjs [--wasm-build DIR] [--host-build DIR] [--chrome BIN] [--headed]
       [--timeout MS] [--screenshot-dir DIR]`);
} else {
  await run();
}
