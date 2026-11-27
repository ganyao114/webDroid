import assert from 'node:assert/strict';
import { once } from 'node:events';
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
const networkErrors = new Set(['网络错误', '当前无网络，请检查后重试', '网络不稳定']);

const hasPrivacyDialog = labels => labels.some(({ text }) => privacyTitles.has(text));

function feedText(labels) {
  return labels.filter(({ text, x, y }) => {
    const label = text.trim();
    return x < width * .78 && y > height * .65 && y < height * .93 &&
      (label.startsWith('@') || (label.length >= 5 && /\p{L}/u.test(label)));
  }).map(({ text }) => text.trim());
}

const feedAuthor = labels => feedText(labels).find(text => text.startsWith('@'));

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
  const report = { errors: [], guestWorkerExceptions: {}, screenshots: [],
    nativePlayback: { tlsVerifierCalls: 0, tlsOpenFailures: 0, softwareDecoderCreations: 0 } };
  let server, browser, send, last, stopDecoderTrace, pageReady = false;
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
      } else if (type === 'warning' || type === 'log') {
        const label = 'Android stderr: Uncaught guest worker exception: ';
        for (const { value } of args) {
          if (typeof value !== 'string') continue;
          if (value.includes('verify_custom_callbak') && value.includes('try do verify call')) {
            ++report.nativePlayback.tlsVerifierCalls;
          }
          if (value.includes('vcn_tls_open') && value.includes('open fail')) ++report.nativePlayback.tlsOpenFailures;
          if (value.includes('ByteVC1 decoder') && value.includes('is created')) ++report.nativePlayback.softwareDecoderCreations;
          if (!value.startsWith(label)) continue;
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
    const decoderTrace = report.decoderTrace = { videoToolbox: 0, ffmpeg: 0 };
    cdp.on('Tracing.dataCollected', ({ value }) => {
      for (const { name } of value) {
        if (name === 'VideoToolboxVideoDecoder') ++decoderTrace.videoToolbox;
        if (name === 'FFmpegVideoDecoder') ++decoderTrace.ffmpeg;
      }
    });
    await cdp.send('Tracing.start', { categories: 'media', transferMode: 'ReportEvents' });
    stopDecoderTrace = async () => {
      stopDecoderTrace = undefined;
      await Promise.all([cdp.send('Tracing.end'),
        once(cdp, 'Tracing.tracingComplete', { signal: AbortSignal.timeout(10_000) })]);
    };

    report.cold = await boot('cold');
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
    }).catch(error => {
      const author = feedAuthor(last?.labels ?? []);
      if (report.errors.length || !author || !last.stats || hasPrivacyDialog(last.labels)) throw error;
      report.video1Failure = { error: error.message, author, metrics: metrics(last.stats) };
      return null;
    });
    if (first) {
      report.video1 = first.metrics;
      report.screenshots.push(await save(1, first.screenshot));
    }
    const firstAuthor = first?.author ?? report.video1Failure.author;
    const inputBeforeSwipe = last.stats.inputEventsProcessed;
    await swipe(.78, .27);
    const second = await playback('video 2 after upward swipe', ({ labels, stats }) =>
      stats.inputEventsProcessed >= inputBeforeSwipe + 3 &&
      feedAuthor(labels) !== firstAuthor);
    report.video2 = second.metrics;
    report.swipeInputEvents = last.stats.inputEventsProcessed - inputBeforeSwipe;
    if (first) {
      report.swipeRgbDifference = rgbDifference(first.pixels, second.pixels);
      assert(report.swipeRgbDifference >= 3, 'The swipe did not change the video viewport');
    }
    report.screenshots.push(await save(2, second.screenshot));
    if (!first) throw new Error(report.video1Failure.error);
    assert(report.privacyConsentTapped, 'Cold boot did not display and accept the privacy dialog');
    await stopDecoderTrace();
    assert(decoderTrace.videoToolbox > 0 && decoderTrace.ffmpeg === 0,
      'Chrome did not use VideoToolbox hardware decoding for the live feed');

    await evaluate('douyinTest.app.close()');
    report.warm = await boot('warm');
    assert.deepEqual(report.errors, []);
    await evaluate('douyinTest.app.close()');
    console.log(JSON.stringify({ ...report, ok: true }, null, 2));
  } catch (error) {
    const failure = { error: error.message, lastPhase: last?.phase,
      lastLabels: last?.labels.map(label => label.text), lastMetrics: last?.stats && metrics(last.stats) };
    await stopDecoderTrace?.().catch(traceError => { report.decoderTraceError = traceError.message; });
    if (report.cold && !report.warm && report.errors.length === 0) {
      try {
        await evaluate('douyinTest.app.close()');
        report.warm = await boot('warm');
      } catch (warmError) {
        report.warmBootError = warmError.message;
        report.warmBootPhase = last?.phase;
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
      last = await evaluate(`({ time: performance.now(), url: location.href, ready: globalThis.douyinTest?.firstFrameMs,
        phase: globalThis.douyinTest?.phase,
        isolated: crossOriginIsolated, stats: globalThis.douyinTest?.app?.stats(),
        labels: globalThis.douyinTest?.app?.labels() ?? [], errors: globalThis.douyinTest?.errors ?? [] })`);
      last.errors.forEach(captureError);
      assert.deepEqual(report.errors, [], description);
      assert(!last.stats?.finishing, 'Douyin finished running');
      const found = await predicate(last);
      if (found) return found;
      await onPending?.(last);
      await delay(100);
    }
    throw new Error(`Timed out waiting for ${description}`);
  }

  async function boot(kind) {
    const url = new URL(douyinPage, server.origin);
    url.searchParams.set('boot', kind);
    const { errorText } = await send('Page.navigate', { url: url.href });
    assert(!errorText, errorText);
    pageReady = true;
    const state = await waitFor(`${kind} first frame from the official APK`, snapshot =>
      snapshot.url === url.href && snapshot.ready && snapshot.stats && snapshot);
    const { stats } = state;
    assert.equal(state.isolated, true);
    assert.equal(stats.backend, 'webgpu');
    assert.equal(stats.package, 'com.ss.android.ugc.aweme');
    assert.equal(stats.versionName, '41.3.0');
    assert.equal(stats.versionCode, 410301);
    assert.equal(stats.nativeAbi, 'arm64-v8a');
    assert.equal(stats.dexFiles, 54);
    assert.equal(stats.dexClasses, 570034);
    if (kind === 'warm') {
      assert(stats.dexClassCacheHits > 0, 'Warm boot missed the OPFS DEX class index');
      assert(stats.jitCacheLoaded > 0 && stats.jitCacheHits > 0, 'Warm boot missed the IndexedDB JIT cache');
    }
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
    let start, firstImage, author;
    return waitFor(`sustained playback of ${description}`, async snapshot => {
      const { stats, labels } = snapshot;
      const currentAuthor = feedAuthor(labels);
      if (!currentAuthor || !stats || !matches(snapshot) || !labels.some(({ text }) => text === '推荐') ||
          hasPrivacyDialog(labels) || labels.some(({ text }) => networkErrors.has(text))) {
        start = undefined;
        return;
      }
      assert.equal(stats.audio_error, undefined);
      assert.equal(stats.errors, 0);
      assert.equal(stats.unsupported, 0);
      assert.equal(stats.input_dropped, 0);
      if (stats.audio_state !== 'running' || stats.audio_frames === 0) return;
      assert.equal(stats.audio_sample_rate, 48_000);
      if (!start || author !== currentAuthor) {
        start = snapshot;
        author = currentAuthor;
        firstImage = await capture();
        return;
      }
      const elapsed = (snapshot.time - start.time) / 1000;
      if (elapsed < 1.2) return;
      const image = await capture();
      const audioFrames = stats.audio_frames - start.stats.audio_frames;
      const decoded = stats.decoded - start.stats.decoded;
      const videoUploads = stats.videoUploads - start.stats.videoUploads;
      const bitmapUploads = stats.bitmap_uploads - start.stats.bitmap_uploads;
      const fps = (stats.presentedFrames - start.stats.presentedFrames) / elapsed;
      const motion = rgbDifference(firstImage.pixels, image.pixels);
      const interval = { author, fps, p95FrameMs: stats.p95_frame_ms, elapsed, decoded, videoUploads,
        bitmapUploads, audioFrames, sampleRate: stats.audio_sample_rate,
        rgbDifference: motion, freeHeadroomBytes: stats.freeHeadroomBytes };
      if (decoded > 0 && videoUploads > 0 && audioFrames > 0 && fps >= 50 && motion > 5) {
        delete report.lastPlaybackInterval;
        return { ...image, author, metrics: interval };
      }
      report.lastPlaybackInterval = interval;
      start = snapshot;
      firstImage = image;
    }, onPending);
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
    'backend', 'avg_fps', 'presentedFrames', 'decoded', 'videoUploads', 'bitmap_uploads',
    'audio_frames', 'audio_sample_rate', 'inputEventsProcessed'];
  return Object.fromEntries(keys.map(key => [key, stats[key]]));
}

if (values.help) {
  console.log(`Run the live Douyin 41.3.0 feed in Chrome 158 with WebGPU.
  node run_chrome_e2e.mjs [--wasm-build DIR] [--host-build DIR] [--chrome BIN] [--headed]
       [--timeout MS] [--screenshot-dir DIR]`);
} else {
  await run();
}
