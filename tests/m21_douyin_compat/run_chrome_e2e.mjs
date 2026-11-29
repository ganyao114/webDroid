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
  'screenshot-dir': { type: 'string' }, width: { type: 'string' }, height: { type: 'string' },
} });

const rateSettingsBudget = 45_000;
const minVideoUploadsPerSecond = 18;
const minAudioFramesPerSecond = 30_000;
const privacyTitles = new Set(['个人信息保护指引', '用户协议及隐私保护']);
const networkErrors = new Set(['网络错误', '当前无网络，请检查后重试', '网络不稳定']);
const newDecoderTrace = () => ({ videoToolbox: 0, ffmpeg: 0 });
const playbackMarkPrefix = 'douyin-playback-sample-';
// An omitted ByteVC1 setting leaves Douyin's default in effect. The media
// traces below verify which decoder actually played each video.
const hasHardwareFlags = decoder => decoder?.player === 0 && decoder.h264 === 1 &&
  (decoder.bytevc1 === 1 || decoder.bytevc1 === -1);

const hasPrivacyDialog = labels => labels.some(({ text }) => privacyTitles.has(text));
const hasUpdateDialog = labels => labels.some(({ text }) => text === '检测到更新');
const hasYouthPrompt = labels => labels.some(({ text }) => text === '开启未成年人模式');
const guestLoginActivity = 'com.ss.android.ugc.aweme.account.business.login.DYLoginActivity';
const hasGuestLoginSheet = labels => labels.some(({ text }) => text === '登录后，体验完整功能') ||
  labels.some(({ text }) => text === '一键登录') && labels.some(({ text }) => text === '其他方式登录');
const hasGuestLogin = ({ labels, stats }) => stats?.activity === guestLoginActivity || hasGuestLoginSheet(labels);
const nativePlaybackLogs = {
  tlsVerifierCalls: /<tls_openssl\.c verify_custom_callbak \d+> try do verify call/g,
  tlsOpenFailures: /<tls_openssl\.c vcn_tls_open \d+> open fail/g,
  softwareDecoderCreations: /ByteVC1 decoder[^\r\n]*?is created/g,
};

function feedText(labels, width, height) {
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
  const viewport = { width: Number(values.width ?? 480), height: Number(values.height ?? 800) };
  assert(Object.values(viewport).every(side => Number.isSafeInteger(side) && side > 0), 'Invalid viewport size');
  let { width, height } = viewport;
  const surfaceX = () => (viewport.width - width) / 2;
  const surfaceY = () => (viewport.height - height) / 2;
  const hasRecommendationFeed = labels => labels.some(({ text, y }) => text === '推荐' && y < height * .15) &&
    labels.some(({ text, y }) => text === '首页' && y > height * .9);
  const feedAuthor = labels => feedText(labels, width, height).find(text => text.startsWith('@'));
  const newNativePlayback = () => ({ tlsVerifierCalls: 0, tlsOpenFailures: 0, softwareDecoderCreations: 0 });
  const report = { viewport, errors: [], guestWorkerExceptions: {}, screenshots: [], decoderTrace: newDecoderTrace(),
    nativePlayback: newNativePlayback(), tlsDiagnostics: [], warmNetworkErrors: [] };
  let warmBoot = false;
  let server, browser, send, last, stopDecoderTrace, pageReady = false;
  let playbackSamples = 0;
  let lastPromptTap = -Infinity;
  let guestLoginAttempt;
  const playbackMarks = new Map();
  const videoToolboxFrames = [];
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
          if (value.includes('vcn_print_tls_error') || value.includes('Unable to negotiate TLS/SSL session') ||
              value.includes('vcn_tls_open') && value.includes('error ret:')) {
            report.tlsDiagnostics.push({ boot: warmBoot ? 'warm' : 'cold', message: value });
          }
          for (const [key, pattern] of Object.entries(nativePlaybackLogs)) {
            const count = value.match(pattern)?.length ?? 0;
            report.nativePlayback[key] += count;
            if (warmBoot) report.warmNativePlayback[key] += count;
          }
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
    await send('Emulation.setDeviceMetricsOverride', { ...viewport, deviceScaleFactor: 1, mobile: false });
    await send('Emulation.setTouchEmulationEnabled', { enabled: true, maxTouchPoints: 1 });
    let decoderTrace;
    cdp.on('Tracing.dataCollected', ({ value }) => {
      if (!decoderTrace) return;
      for (const { name, cat, ts, args } of value) {
        if (cat === 'blink.user_timing' && name.startsWith(playbackMarkPrefix)) {
          playbackMarks.set(name, ts);
        } else if (cat === 'media' && (name === 'FFmpegVideoDecoder' ||
            typeof args?.decoder === 'string' && args.decoder.startsWith('FFmpegVideoDecoder ('))) {
          ++decoderTrace.ffmpeg;
        } else if (cat === 'media' && name === 'MojoVideoDecoderService::OnDecoderOutput' &&
            typeof args?.video_frame === 'string' && args.video_frame.includes('MacosVideoToolbox') &&
            /\blabel: VideoToolboxVideoDecoder\b/.test(args.video_frame)) {
          // Chrome may label the first decoder selection "Unknown Video Decoder"
          // before Mojo has initialized it. The GPU's output identifies the
          // decoder that actually produced each frame.
          ++decoderTrace.videoToolbox;
          if (warmBoot) videoToolboxFrames.push(ts);
        }
      }
    });
    async function startDecoderTrace(trace, categories) {
      decoderTrace = trace;
      await cdp.send('Tracing.start', { categories, transferMode: 'ReportEvents' });
      stopDecoderTrace = async () => {
        stopDecoderTrace = undefined;
        const [, [traceResult]] = await Promise.all([cdp.send('Tracing.end'),
          once(cdp, 'Tracing.tracingComplete', { signal: AbortSignal.timeout(10_000) })]);
        decoderTrace = undefined;
        assert(!traceResult?.dataLossOccurred, 'Chrome dropped media trace events');
      };
    }

    await startDecoderTrace(report.coldDecoderTrace = newDecoderTrace(), 'media');
    report.cold = await boot('cold');
    const consent = await waitFor('the cold launch privacy consent', ({ labels }) =>
      hasPrivacyDialog(labels) && labels.findLast(({ text }) => text === '同意'));
    const inputBeforeTap = last.stats.inputEventsProcessed;
    const consentAt = await evaluate('Date.now()');
    await touch('touchStart', consent);
    await touch('touchEnd');
    report.privacyConsentTapped = true;
    let lastConsentMs = last.time;
    let consentInput = inputBeforeTap + 2;
    const dismissConsent = async ({ labels, stats, time }) => {
      if (!hasPrivacyDialog(labels)) return false;
      const consent = labels.findLast(({ text }) => text === '同意');
      if (consent && stats?.inputEventsProcessed >= consentInput && time - lastConsentMs >= 2000) {
        lastConsentMs = time;
        consentInput = stats.inputEventsProcessed + 2;
        await touch('touchStart', consent);
        await touch('touchEnd');
      }
      return true;
    };
    await waitFor('recommendation tab and processed tap', ({ labels, stats }) =>
      stats?.inputEventsProcessed >= inputBeforeTap + 2 && !hasPrivacyDialog(labels), dismissConsent);
    let lastDataFlush, candidate;
    let nextRateSettingsPoll = 0;
    const observeRateSettings = async () => {
      const saved = await evaluate('douyinTest.rateSettings()');
      if (!saved || saved.modified === candidate?.modified && saved.name === candidate.name &&
          saved.record === candidate.record) return;
      candidate = saved;
      report.rateSettings = { storage: saved.storage, file: saved.name, decoder: saved.decoder,
        savedMsAfterConsent: saved.modified - consentAt,
        observedMsAfterConsent: await evaluate('Date.now()') - consentAt };
    };
    await waitFor('a post-consent write of the hardware decoder settings', async ({ stats, time }) => {
      // An archive commit can race the read or reach OPFS before the compositor reports its counters.
      if (stats?.appDataFlushes !== lastDataFlush || time >= nextRateSettingsPoll) {
        lastDataFlush = stats?.appDataFlushes;
        nextRateSettingsPoll = time + 1000;
        await observeRateSettings();
      }
      return candidate?.modified >= consentAt && hasHardwareFlags(candidate.decoder);
    }, dismissConsent, { budget: Math.min(timeout, rateSettingsBudget), allowTimeout: true });
    report.coldAfterConsent = metrics(last.stats);
    await evaluate('douyinTest.app.close()');
    report.coldShutdownCompleted = true;
    await observeRateSettings();
    await stopDecoderTrace();
    report.coldNativePlayback = { ...report.nativePlayback };

    const hardwareEnabled = hasHardwareFlags(candidate?.decoder);
    await startDecoderTrace(report.decoderTrace, 'media,blink.user_timing');
    report.warm = await boot('warm');
    const warmSettings = await evaluate('douyinTest.rateSettings()');
    report.warmRateSettings = warmSettings && { storage: warmSettings.storage, file: warmSettings.name,
      decoder: warmSettings.decoder };
    if (hardwareEnabled) {
      assert.equal(warmSettings?.name, candidate.name, 'Warm boot missed the saved decoder settings file');
      assert.deepEqual(warmSettings.decoder, candidate.decoder, 'Warm boot changed the saved decoder flags');
    }
    await waitFor('returning user recommendation feed', snapshot => {
      assert(!hasPrivacyDialog(snapshot.labels), 'Warm boot requested privacy consent again');
      return !hasGuestLogin(snapshot) && !hasUpdateDialog(snapshot.labels) && !hasYouthPrompt(snapshot.labels) &&
        hasRecommendationFeed(snapshot.labels);
    }, dismissBlockingDialog);
    // An unmapped key gives the web audio context a trusted gesture without tapping the guest UI.
    await pressKey('F2', 113);
    await waitFor('running warm-boot audio context', ({ stats }) => stats?.audio_state === 'running',
      dismissBlockingDialog);
    let lastRefreshMs = last.time;
    let refreshInput = last.stats.inputEventsProcessed;
    const first = await playback('video 1', hardwareEnabled, undefined, async snapshot => {
      const { labels, stats, time } = snapshot;
      assert(!hasPrivacyDialog(labels), 'Warm boot requested privacy consent again');
      const retry = labels.some(({ text }) => networkErrors.has(text)) &&
        labels.find(({ text }) => text === '重试');
      if (!retry || time - lastRefreshMs < 20_000 || stats?.inputEventsProcessed < refreshInput ||
          stats?.decoded > 0 || !hasRecommendationFeed(labels)) return;
      lastRefreshMs = time;
      refreshInput = stats.inputEventsProcessed + 2;
      report.feedRefreshes = (report.feedRefreshes ?? 0) + 1;
      await touch('touchStart', retry);
      await touch('touchEnd');
    });
    report.video1 = first.metrics;
    const inputBeforeSwipe = last.stats.inputEventsProcessed;
    await swipe(.78, .27);
    const second = await playback('video 2 after upward swipe', hardwareEnabled, ({ labels, stats }) =>
      stats.inputEventsProcessed >= inputBeforeSwipe + 3 && stats.configured >= 2 &&
      feedAuthor(labels) !== first.author);
    report.video2 = second.metrics;
    report.lastMetrics = metrics(last.stats);
    report.swipeInputEvents = last.stats.inputEventsProcessed - inputBeforeSwipe;
    report.swipeRgbDifference = rgbDifference(first.pixels, second.pixels);
    assert(report.swipeRgbDifference >= 3, 'The swipe did not change the video viewport');
    await stopDecoderTrace();
    report.video1DecoderTrace = tracePlayback(first);
    report.video2DecoderTrace = tracePlayback(second);
    await evaluate('douyinTest.app.close()');
    assert(hasHardwareFlags(candidate?.decoder), 'Saved rate settings lack the hardware decoder flags');
    assert.equal(candidate.storage, 'keva', 'Cold boot did not persist the decoder settings in Keva');
    assert.equal(report.warmRateSettings?.storage, 'keva', 'Warm boot did not restore the decoder settings from Keva');
    assert.deepEqual(report.warmNetworkErrors, [], 'Warm boot displayed a network error');
    assert.equal(report.coldNativePlayback.tlsOpenFailures, 0, 'Cold playback reported TLS open failures');
    assert.equal(report.nativePlayback.tlsOpenFailures, 0, 'Live playback reported TLS open failures');
    assert.equal(report.warmNativePlayback.tlsOpenFailures, 0, 'Warm playback reported TLS open failures');
    assert.deepEqual(report.tlsDiagnostics, [], 'Cold or warm playback reported TLS negotiation errors');
    assert.equal(report.warmNativePlayback.softwareDecoderCreations, 0, 'Warm boot created a ByteVC1 software decoder');
    for (const [index, trace] of [report.video1DecoderTrace, report.video2DecoderTrace].entries()) {
      assert(trace.videoToolbox > 0 && trace.ffmpeg === 0,
        `Chrome did not use VideoToolbox hardware decoding for video ${index + 1}`);
    }
    assert([first, second].every(({ metrics }) => metrics.decoded > 0 && metrics.videoUploads > 0));
    assert(report.rateSettings.savedMsAfterConsent >= 0 && report.rateSettings.savedMsAfterConsent <= rateSettingsBudget,
      'Douyin did not save its rate settings within 45 seconds of the consent tap');
    assert.deepEqual(report.errors, []);
    report.screenshots.push(await save(1, first.screenshot), await save(2, second.screenshot));
    console.log(JSON.stringify({ ...report, ok: true }, null, 2));
  } catch (error) {
    const failure = { error: error.message, lastPhase: last?.phase, lastActivity: last?.stats?.activity,
      lastLabels: last?.labels.map(label => label.text), lastMetrics: last?.stats && metrics(last.stats) };
    await stopDecoderTrace?.().catch(traceError => { report.decoderTraceError = traceError.message; });
    if (report.cold && !report.warm && report.errors.length === 0 &&
        (!last?.url || new URL(last.url).searchParams.get('boot') !== 'warm')) {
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

  async function waitFor(description, predicate, onPending,
    { budget = timeout, allowTimeout = false, tracePlaybackSamples = false } = {}) {
    const deadline = performance.now() + budget;
    while (performance.now() < deadline) {
      const mark = tracePlaybackSamples ? playbackMarkPrefix + ++playbackSamples : undefined;
      // Trace the same interval as the counters. Screenshot capture and pixel
      // readback can wait for the compositor after this snapshot.
      const clock = mark ? `performance.mark(${JSON.stringify(mark)}).startTime` : 'performance.now()';
      last = await evaluate(`({ time: ${clock}, url: location.href, ready: globalThis.douyinTest?.firstFrameMs,
        phase: globalThis.douyinTest?.phase,
        isolated: crossOriginIsolated, stats: globalThis.douyinTest?.app?.stats(),
        labels: globalThis.douyinTest?.app?.labels() ?? [], errors: globalThis.douyinTest?.errors ?? [] })`);
      last.mark = mark;
      last.errors.forEach(captureError);
      if (warmBoot) {
        if (guestLoginAttempt && !hasGuestLogin(last) && hasRecommendationFeed(last.labels)) {
          if (last.stats?.inputEventsProcessed >= guestLoginAttempt.input)
            report.guestLoginDismissals = (report.guestLoginDismissals ?? 0) + 1;
          guestLoginAttempt = undefined;
        }
        for (const { text } of last.labels) {
          if (networkErrors.has(text) && !report.warmNetworkErrors.includes(text)) report.warmNetworkErrors.push(text);
        }
      }
      assert.deepEqual(report.errors, [], description);
      assert(!last.stats?.finishing, 'Douyin finished running');
      const found = await predicate(last);
      if (found) return found;
      await onPending?.(last);
      await delay(100);
    }
    if (!allowTimeout) throw new Error(`Timed out waiting for ${description}`);
  }

  async function boot(kind) {
    if (kind === 'warm') {
      warmBoot = true;
      report.warmNativePlayback = newNativePlayback();
    }
    const url = new URL(douyinPage, server.origin);
    url.searchParams.set('boot', kind);
    const { errorText } = await send('Page.navigate', { url: url.href });
    assert(!errorText, errorText);
    pageReady = true;
    let state;
    try {
      state = await waitFor(`${kind} first frame from the official APK`, snapshot =>
        snapshot.url === url.href && snapshot.ready && snapshot.stats && snapshot);
    } catch (error) {
      if (kind === 'warm') {
        report.warmBootError = error.message;
        report.warmBootPhase = last?.phase;
      }
      throw error;
    }
    const { stats } = state;
    width = stats.surfaceWidth;
    height = stats.surfaceHeight;
    assert.equal(state.isolated, true);
    assert.equal(stats.backend, 'webgpu');
    assert.equal(stats.package, 'com.ss.android.ugc.aweme');
    assert.equal(stats.versionName, '41.3.0');
    assert.equal(stats.versionCode, 410301);
    assert.equal(stats.nativeAbi, 'arm64-v8a');
    assert.equal(stats.dexFiles, 54);
    assert.equal(stats.dexClasses, 570034);
    assert.equal(stats.appDataErrors, 0);
    if (kind === 'warm') {
      assert(stats.appDataRestoredFiles > 0 && stats.appDataRestoredBytes > 0, 'Warm boot missed private app data');
      assert(stats.dexClassCacheHits > 0, 'Warm boot missed the OPFS DEX class index');
      assert(stats.jitCacheLoaded > 0 && stats.jitCacheHits > 0, 'Warm boot missed the IndexedDB JIT cache');
    } else assert.equal(stats.appDataRestoredFiles, 0, 'Cold boot restored private app data');
    return { firstFrameMs: state.ready, ...metrics(stats) };
  }

  function touch(type, point) {
    return send('Input.dispatchTouchEvent', { type, touchPoints: point
      ? [{ x: surfaceX() + point.x, y: surfaceY() + point.y, id: 0 }] : [] });
  }

  async function pressKey(key, windowsVirtualKeyCode) {
    for (const type of ['rawKeyDown', 'keyUp'])
      await send('Input.dispatchKeyEvent', { type, key, code: key, windowsVirtualKeyCode });
  }

  async function guestLoginCloseControl() {
    const { data } = await send('Page.captureScreenshot', { format: 'png', fromSurface: true });
    return evaluate(`(async () => {
      const image = await createImageBitmap(await (await fetch('data:image/png;base64,${data}')).blob());
      const width = Math.floor(${width} * .15), height = Math.floor(${height} * .11);
      const canvas = new OffscreenCanvas(width, height);
      const context = canvas.getContext('2d');
      context.drawImage(image, ${surfaceX()}, ${surfaceY()}, width, height, 0, 0, width, height);
      image.close();
      const pixels = context.getImageData(0, 0, width, height).data;
      const brightness = (x, y) => {
        const offset = (y * width + x) * 4;
        return Math.max(pixels[offset], pixels[offset + 1], pixels[offset + 2]);
      };
      const corners = [brightness(4, 4), brightness(width - 5, 4),
        brightness(4, height - 5), brightness(width - 5, height - 5)].sort((a, b) => a - b);
      const background = (corners[1] + corners[2]) / 2;
      const contrast = (x, y) => Math.abs(brightness(x, y) - background) >= 22;
      let left = width, top = height, right = 0, bottom = 0;
      for (let y = 4; y < height; ++y) {
        for (let x = 4; x < width; ++x) {
          if (!contrast(x, y)) continue;
          left = Math.min(left, x);
          top = Math.min(top, y);
          right = Math.max(right, x);
          bottom = Math.max(bottom, y);
        }
      }
      const spanX = right - left, spanY = bottom - top;
      if (spanX < 7 || spanY < 7 || spanX > 30 || spanY > 30 || spanX > spanY * 1.4 || spanY > spanX * 1.4)
        return null;
      const x = Math.round((left + right) / 2), y = Math.round((top + bottom) / 2);
      const dx = Math.round(spanX * .3), dy = Math.round(spanY * .3);
      const diagonals = contrast(x, y) && contrast(x - dx, y - dy) && contrast(x - dx, y + dy) &&
        contrast(x + dx, y - dy) && contrast(x + dx, y + dy);
      const axes = contrast(x - dx, y) || contrast(x + dx, y) || contrast(x, y - dy) || contrast(x, y + dy);
      return diagonals && !axes ? { x, y } : null;
    })()`);
  }

  async function dismissBlockingDialog(snapshot) {
    if (!hasGuestLogin(snapshot)) return dismissFeedPrompt(snapshot);
    const { stats, time } = snapshot;
    if (!stats) return true;
    const activity = stats.activity;
    const previous = guestLoginAttempt?.activity === activity ? guestLoginAttempt : undefined;
    if (previous && time - previous.time <
        (stats.inputEventsProcessed >= previous.input ? 750 : 2000)) return true;

    // The full-screen activity can handle Back as soon as it is active.
    // For a sheet, use the rendered close control when it can be located.
    const tryClose = previous ? previous.action === 'back' : activity !== guestLoginActivity;
    const close = tryClose ? await guestLoginCloseControl() : null;
    const current = await evaluate('({ stats: douyinTest.app.stats(), labels: douyinTest.app.labels(), time: performance.now() })');
    if (current.stats?.activity !== activity || !hasGuestLogin(current)) return true;
    const action = close ? 'close' : 'back';
    if (close) {
      await touch('touchStart', close);
      await touch('touchEnd');
    } else if (!await evaluate('douyinTest.app.sendBack()')) {
      return true;
    }
    guestLoginAttempt = { activity, action, time: current.time, input: current.stats.inputEventsProcessed + 2 };
    (report.guestLoginActions ??= []).push(action);
    return true;
  }

  async function dismissFeedPrompt({ labels, time }) {
    const label = hasUpdateDialog(labels) ? '以后再说' : hasYouthPrompt(labels) ? '不再提醒' : undefined;
    if (!label) return false;
    const later = labels.findLast(({ text }) => text === label);
    if (later && time - lastPromptTap >= 2000) {
      lastPromptTap = time;
      await touch('touchStart', later);
      await touch('touchEnd');
    }
    return true;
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
      context.drawImage(image, ${surfaceX() + width * .2}, ${surfaceY() + height * .17}, ${width * .52}, ${height * .53},
        0, 0, canvas.width, canvas.height);
      image.close();
      return Array.from(context.getImageData(0, 0, canvas.width, canvas.height).data);
    })()`);
    return { screenshot: Buffer.from(data, 'base64'), pixels };
  }

  function tracePlayback({ startMark, mark }) {
    const start = playbackMarks.get(startMark);
    const end = playbackMarks.get(mark);
    assert(start < end, 'Chrome did not trace the playback sample interval');
    return {
      videoToolbox: videoToolboxFrames.filter(ts => ts >= start && ts <= end).length,
      ffmpeg: report.decoderTrace.ffmpeg,
    };
  }

  async function playback(description, hardwareEnabled, matches = () => true, onPending) {
    let start, firstImage, author;
    return waitFor(`sustained playback of ${description}`, async snapshot => {
      const { stats, labels } = snapshot;
      assert(!hasPrivacyDialog(labels), 'Warm boot requested privacy consent again');
      const currentAuthor = feedAuthor(labels);
      if (!currentAuthor || !stats || !matches(snapshot) || hasGuestLogin(snapshot) || hasUpdateDialog(labels) ||
          hasYouthPrompt(labels) || !hasRecommendationFeed(labels) || labels.some(({ text }) => networkErrors.has(text))) {
        start = undefined;
        return;
      }
      assert.equal(stats.audio_error, undefined, 'Warm playback reported an audio error');
      assert.equal(stats.errors, 0, 'Warm playback reported a codec error');
      assert.equal(stats.unsupported, 0, 'Warm playback attempted an unsupported codec');
      assert.equal(stats.input_dropped, 0, 'The foreground input queue dropped events');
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
      const audioUnderrunFrames = stats.audio_underrun_frames - start.stats.audio_underrun_frames;
      const decoded = stats.decoded - start.stats.decoded;
      const videoUploads = stats.videoUploads - start.stats.videoUploads;
      const bitmapUploads = stats.bitmap_uploads - start.stats.bitmap_uploads;
      const fps = (stats.presentedFrames - start.stats.presentedFrames) / elapsed;
      const motion = rgbDifference(firstImage.pixels, image.pixels);
      const videoUploadsPerSecond = videoUploads / elapsed;
      const audioFramesPerSecond = audioFrames / elapsed;
      const interval = { author, fps, p95FrameMs: stats.p95_frame_ms, elapsed, decoded, videoUploads,
        bitmapUploads, audioFrames, audioUnderrunFrames, sampleRate: stats.audio_sample_rate,
        videoUploadsPerSecond, audioFramesPerSecond,
        rgbDifference: motion, freeHeadroomBytes: stats.freeHeadroomBytes };
      // Record what played even when the settings response omits hardware flags.
      // The acceptance checks still require the WebCodecs path for both videos.
      const advancingVideo = decoded > 0 && videoUploads > 0 || !hardwareEnabled && bitmapUploads > 0;
      if (advancingVideo && audioFrames > 0 && fps >= 50 && motion > 5 &&
          videoUploadsPerSecond >= minVideoUploadsPerSecond && audioFramesPerSecond >= minAudioFramesPerSecond) {
        delete report.lastPlaybackInterval;
        return { ...image, startMark: start.mark, mark: snapshot.mark, author, metrics: interval };
      }
      report.lastPlaybackInterval = interval;
      start = snapshot;
      firstImage = image;
    }, async snapshot => {
      if (!await dismissBlockingDialog(snapshot)) await onPending?.(snapshot);
    }, { budget: hardwareEnabled ? timeout : Math.min(timeout, 60_000), tracePlaybackSamples: true });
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
    'appDataRestoredFiles', 'appDataRestoredBytes', 'appDataSavedFiles', 'appDataFlushes',
    'javaTier1Attempts', 'javaTier1Compiles', 'javaTier1Calls', 'javaTier1Bytes', 'javaTier1CompileMs',
    'javaTier1ModuleCount',
    'nativeJitTier0Exits', 'nativeTier0Dispatches', 'nativeTier0Instructions', 'nativeJitUnitsInstalled',
    'surfaceWidth', 'surfaceHeight',
    'backend', 'avg_fps', 'p95_frame_ms', 'presentedFrames', 'configured', 'decoded', 'presented', 'videoUploads',
    'bitmap_uploads', 'errors', 'unsupported', 'input_dropped', 'audio_error',
    'audio_frames', 'audio_sample_rate', 'audio_underrun_frames', 'inputEventsProcessed'];
  return { ...Object.fromEntries(keys.map(key => [key, stats[key]])), jitEvictions: stats.bootProfile?.jitEvictions };
}

if (values.help) {
  console.log(`Run the live Douyin 41.3.0 feed in Chrome 158 with WebGPU.
  node run_chrome_e2e.mjs [--wasm-build DIR] [--host-build DIR] [--chrome BIN] [--headed]
       [--timeout MS] [--screenshot-dir DIR] [--width PX] [--height PX]`);
} else {
  await run();
}
