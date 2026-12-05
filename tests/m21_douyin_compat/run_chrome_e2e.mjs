import assert from 'node:assert/strict';
import { once } from 'node:events';
import { mkdir, writeFile } from 'node:fs/promises';
import { join, resolve } from 'node:path';
import { setTimeout as delay } from 'node:timers/promises';
import { parseArgs } from 'node:util';

import { launchChrome } from '../../tools/chrome_harness/cdp_client.mjs';
import {
  analyzeTraceThread, calibrateHost, quantile, scaleTimeoutBudget, summarizeJavaJitCache, summarizeWorkerBalance,
} from '../../tools/chrome_harness/perf_standard.mjs';
import { startServer } from '../../tools/chrome_harness/serve.mjs';
import { defaultWasmBuild, douyinPage, stageM9Browser } from '../m9_launcher3_chrome_e2e/stage_browser.mjs';
import { usesHardwareDecoder } from '../../web/launcher/douyin_rate_settings.mjs';

const { values } = parseArgs({ options: {
  help: { type: 'boolean', short: 'h' }, 'wasm-build': { type: 'string' }, 'host-build': { type: 'string' },
  chrome: { type: 'string' }, headed: { type: 'boolean' }, timeout: { type: 'string' },
  perf: { type: 'boolean' }, 'cpu-profile': { type: 'string' }, 'chrome-trace': { type: 'string' },
  'screenshot-dir': { type: 'string' }, width: { type: 'string' }, height: { type: 'string' },
} });

const rateSettingsBudget = 45_000;
const minVideoUploadsPerSecond = 22;
const minAudioFramesPerSecond = 45_600;
const maxAudioUnderrunFrames = 480;
const privacyTitles = new Set(['个人信息保护指引', '用户协议及隐私保护']);
const networkErrors = new Set(['网络错误', '当前无网络，请检查后重试', '网络不稳定']);
const newDecoderTrace = () => ({ videoToolbox: 0, ffmpeg: 0 });
const playbackMarkPrefix = 'douyin-playback-sample-';

function tracedDecoder({ name, cat, args }) {
  if (cat !== 'media') return;
  if (name === 'FFmpegVideoDecoder' ||
      typeof args?.decoder === 'string' && args.decoder.startsWith('FFmpegVideoDecoder (')) return 'ffmpeg';
  // The GPU output identifies the actual decoder even if selection initially reported "Unknown".
  if (name === 'MojoVideoDecoderService::OnDecoderOutput' && typeof args?.video_frame === 'string' &&
      args.video_frame.includes('MacosVideoToolbox') && /\blabel: VideoToolboxVideoDecoder\b/.test(args.video_frame))
    return 'videoToolbox';
}
const hasPrivacyDialog = labels => labels.some(({ text }) => privacyTitles.has(text));
const hasUpdateDialog = labels => labels.some(({ text }) => text === '检测到更新');
const hasYouthPrompt = labels => labels.some(({ text }) => text === '开启未成年人模式');
const guestLoginActivity = 'com.ss.android.ugc.aweme.account.business.login.DYLoginActivity';
const hasGuestLoginSheet = labels => labels.some(({ text }) => text === '登录后，体验完整功能') ||
  labels.some(({ text }) => text === '一键登录') && labels.some(({ text }) => text === '其他方式登录');
const hasGuestLogin = ({ labels, stats }) => stats?.activity === guestLoginActivity || hasGuestLoginSheet(labels);
const hasBlockingPrompt = snapshot => snapshot.stats?.inputModal || hasGuestLogin(snapshot) ||
  hasUpdateDialog(snapshot.labels) || hasYouthPrompt(snapshot.labels);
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

const hasVisiblePixels = pixels => pixels.some((value, index) => index % 4 !== 3 && value > 0);

async function run() {
  const wasmBuild = resolve(values['wasm-build'] ?? defaultWasmBuild);
  const stage = join(wasmBuild, 'launcher-browser');
  const screenshotDir = resolve(values['screenshot-dir'] ?? wasmBuild);
  const hostContention = calibrateHost();
  let hostScale = hostContention.hostScale;
  const timeout = scaleTimeoutBudget(Number(values.timeout ?? 240_000), hostScale);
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
  const report = { viewport, hostContention, errors: [], guestWorkerExceptions: {}, screenshots: [], decoderTrace: newDecoderTrace(),
    nativePlayback: newNativePlayback(), tlsDiagnostics: [], warmNetworkErrors: [] };
  let warmBoot = false;
  let server, browser, cdp, send, last, stopDecoderTrace, pageReady = false;
  let playbackSamples = 0;
  let consentAt;
  let lastPromptTap = -Infinity;
  let guestLoginAttempt;
  const playbackMarks = new Map();
  const videoToolboxFrames = [];
  const foregroundSessions = new Set();
  const pthreadSessions = new Set();
  let decoderTrace;
  const captureError = message => {
    const error = String(message);
    if (!report.errors.includes(error)) report.errors.push(error);
  };

  try {
    await stageM9Browser(stage, { wasmBuild, hostBuild: values['host-build'], includeDouyin: true });
    server = await startServer({ root: stage });
    browser = await launchChrome({ buildDir: wasmBuild, chromePath: values.chrome, headless: !values.headed });
    ({ cdp } = browser);
    ({ product: report.chrome } = await cdp.send('Browser.getVersion'));
    assert.match(report.chrome, /^(?:Headless)?Chrome\/158\./);
    const { targetId } = await cdp.send('Target.createTarget', { url: 'about:blank' });
    const { sessionId } = await cdp.send('Target.attachToTarget', { targetId, flatten: true });
    send = (method, args = {}, commandTimeout) => cdp.send(method, args, sessionId, commandTimeout);

    const observed = new Set([sessionId]);
    const autoAttach = { autoAttach: true, waitForDebuggerOnStart: false, flatten: true,
      filter: [{ type: 'worker' }] };
    cdp.on('Target.attachedToTarget', ({ sessionId: child, targetInfo }, parent) => {
      if (!observed.has(parent)) return;
      observed.add(child);
      if (targetInfo.url.endsWith('/web/launcher/foreground_worker.mjs')) foregroundSessions.add(child);
      if (/\/build\/android_system(?:_large)?\.mjs$/.test(targetInfo.url)) pthreadSessions.add(child);
      void (async () => {
        await cdp.send('Runtime.enable', {}, child);
        await cdp.send('Target.setAutoAttach', autoAttach, child);
      })().catch(error => {
        // A worker can exit between attachment and either of these commands.
        if (!error.message.endsWith(': Session with given id not found.')) captureError(error.message);
      });
    });
    cdp.on('Target.detachedFromTarget', ({ sessionId }) => {
      foregroundSessions.delete(sessionId);
      pthreadSessions.delete(sessionId);
    });
    cdp.on('Runtime.exceptionThrown', ({ exceptionDetails }, session) => {
      if (observed.has(session)) captureError(exceptionDetails.exception?.description ?? exceptionDetails.text);
    });
    cdp.on('Runtime.consoleAPICalled', ({ type, args, timestamp }, session) => {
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
            if (count && key === 'softwareDecoderCreations' && report.cold && !warmBoot)
              report.cold.firstSoftwareDecoderMs ??= timestamp - report.cold.timeOrigin;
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
    cdp.on('Tracing.dataCollected', ({ value }) => {
      if (!decoderTrace) return;
      for (const event of value) {
        const { name, cat, ts } = event;
        if (cat === 'blink.user_timing' && name.startsWith(playbackMarkPrefix)) {
          playbackMarks.set(name, ts);
          continue;
        }
        const decoder = tracedDecoder(event);
        if (!decoder) continue;
        ++decoderTrace[decoder];
        if (decoder === 'videoToolbox') videoToolboxFrames.push(ts);
      }
    });
    await startDecoderTrace(report.coldDecoderTrace = newDecoderTrace(), 'media,blink.user_timing');
    report.cold = await boot('cold');
    report.hostContention = calibrateHost({ dexLoadMs: report.cold.dexLoadMs });
    hostScale = Math.max(hostScale, report.hostContention.hostScale);
    const effectiveRateBudget = scaleTimeoutBudget(rateSettingsBudget, hostScale);
    report.cold.normalizedFirstFrameMs = report.cold.firstFrameMs / hostScale;
    const consent = await waitFor('the cold launch privacy consent', ({ labels }) =>
      hasPrivacyDialog(labels) && labels.findLast(({ text }) => text === '同意'));
    const inputBeforeTap = last.stats.inputEventsProcessed;
    consentAt = await evaluate('Date.now()');
    report.cold.consentMs = consentAt - report.cold.timeOrigin;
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
    let lastDataFlush, candidate, firstHardwareSettings;
    let nextRateSettingsPoll = 0;
    const observeRateSettings = async () => {
      const saved = await evaluate('douyinTest.rateSettings()');
      if (!saved || saved.modified === candidate?.modified && saved.name === candidate.name &&
          saved.record === candidate.record) return;
      candidate = saved;
      if (firstHardwareSettings) return;
      const savedMsAfterConsent = saved.modified - consentAt;
      firstHardwareSettings = savedMsAfterConsent >= 0 && usesHardwareDecoder(saved);
      report.rateSettings = { storage: saved.storage, file: saved.name, decoder: saved.decoder,
        savedMsAfterConsent,
        normalizedSavedMsAfterConsent: savedMsAfterConsent / hostScale,
        effectiveBudgetMs: effectiveRateBudget,
        observedMsAfterConsent: await evaluate('Date.now()') - consentAt };
    };
    await waitFor('a post-consent write of the hardware decoder settings', async ({ stats, time }) => {
      // An archive commit can race the read or reach OPFS before the compositor reports its counters.
      if (stats?.appDataFlushes !== lastDataFlush || time >= nextRateSettingsPoll) {
        lastDataFlush = stats?.appDataFlushes;
        nextRateSettingsPoll = time + 1000;
        await observeRateSettings();
      }
      return stats && candidate?.modified >= consentAt && usesHardwareDecoder(candidate);
    }, async snapshot => {
      if (!await dismissConsent(snapshot)) await dismissBlockingDialog(snapshot);
    }, { budget: Math.min(timeout, effectiveRateBudget), allowTimeout: true });
    if (last.stats?.bootMs !== undefined) report.coldAfterConsent = metrics(last.stats);
    const coldVideo = await playback('the first video after privacy consent', true,
      ({ stats }) => stats.douyinRestartMs === undefined || stats.appDataRestoredFiles > 0);
    assert.equal(last.timeOrigin, report.cold.timeOrigin, 'Cold playback navigated away from the consent page');
    if (report.cold.restartMs !== undefined) assert(last.stats.appDataRestoredFiles > 0, 'Replacement missed its checkpoint');
    assert(coldVideo.metrics.decoded > 0 && coldVideo.metrics.presented > 0 && coldVideo.metrics.videoUploads > 0);
    report.coldVideo = coldVideo.metrics;
    report.coldShutdownMode = await evaluate('douyinTest.app.close()');
    report.coldShutdownCompleted = true;
    await observeRateSettings();
    await stopDecoderTrace();
    report.coldVideoDecoderTrace = tracePlayback(coldVideo, report.coldDecoderTrace);
    assert(report.coldVideoDecoderTrace.videoToolbox > 0 && report.coldVideoDecoderTrace.ffmpeg === 0,
      'Chrome did not use VideoToolbox on the first visit');
    report.coldNativePlayback = { ...report.nativePlayback };

    const hardwareEnabled = usesHardwareDecoder(candidate);
    await startDecoderTrace(report.decoderTrace, 'media,blink.user_timing');
    report.warm = await boot('warm');
    report.warm.normalizedFirstFrameMs = report.warm.firstFrameMs / hostScale;
    report.javaJitCache = summarizeJavaJitCache(report.cold, report.warm);
    const warmSettings = await evaluate('douyinTest.rateSettings()');
    report.warmRateSettings = warmSettings && { storage: warmSettings.storage, file: warmSettings.name,
      decoder: warmSettings.decoder };
    if (hardwareEnabled) {
      assert.equal(warmSettings?.name, candidate.name, 'Warm boot missed the saved decoder settings file');
      assert.deepEqual(warmSettings.decoder, candidate.decoder, 'Warm boot changed the saved decoder flags');
    }
    await waitFor('returning user recommendation feed', snapshot => {
      assert(!hasPrivacyDialog(snapshot.labels), 'Warm boot requested privacy consent again');
      return !hasBlockingPrompt(snapshot) && hasRecommendationFeed(snapshot.labels);
    }, dismissBlockingDialog);
    // An unmapped key gives the web audio context a trusted gesture without tapping the guest UI.
    await pressKey('F2', 113);
    await waitFor('running warm-boot audio context', ({ stats }) => stats?.audio_state === 'running',
      dismissBlockingDialog);
    const first = await playback('video 1', hardwareEnabled, undefined, warmFeedRefresh());
    report.video1 = first.metrics;
    const inputBeforeSwipe = last.stats.inputEventsProcessed;
    const uploadsBeforeSwipe = last.stats.videoUploads;
    const swipeAt = await evaluate('performance.now()');
    const swipeStarted = performance.now();
    await swipe(.78, .27);
    const second = await playback('video 2 after upward swipe', hardwareEnabled, ({ labels, stats, time }) => {
      const nextVideo = stats.inputEventsProcessed >= inputBeforeSwipe + 3 && stats.configured >= 2 &&
        feedAuthor(labels) !== first.author;
      if (nextVideo && stats.videoUploads > uploadsBeforeSwipe) report.swipeFirstVideoMs ??= time - swipeAt;
      return nextVideo;
    });
    report.video2 = second.metrics;
    assert.equal(last.stats.douyinRestartMs, undefined, 'Warm playback reopened its restored guest');
    report.video2TransitionMs = performance.now() - swipeStarted;
    report.lastMetrics = metrics(last.stats);
    report.swipeInputEvents = last.stats.inputEventsProcessed - inputBeforeSwipe;
    report.swipeRgbDifference = rgbDifference(first.pixels, second.pixels);
    assert(report.swipeRgbDifference >= 3, 'The swipe did not change the video viewport');
    await stopDecoderTrace();
    report.video1DecoderTrace = tracePlayback(first);
    report.video2DecoderTrace = tracePlayback(second);
    if (values.perf) await measureWarmPlayback();
    await verifySidebar();
    report.warmShutdownMode = await evaluate('douyinTest.app.close()');
    report.screenshots.push(await save(1, first.screenshot), await save(2, second.screenshot));
    assert(usesHardwareDecoder(candidate), 'Saved rate settings lack the hardware decoder flags');
    assert.equal(candidate.storage, 'keva', 'Cold boot did not persist the decoder settings in Keva');
    assert.equal(report.warmRateSettings?.storage, 'keva', 'Warm boot did not restore the decoder settings from Keva');
    assert.deepEqual(report.warmNetworkErrors, [], 'Warm boot displayed a network error');
    assert.equal(report.coldNativePlayback.tlsOpenFailures, 0, 'Cold playback reported TLS open failures');
    assert.equal(report.nativePlayback.tlsOpenFailures, 0, 'Live playback reported TLS open failures');
    assert.equal(report.warmNativePlayback.tlsOpenFailures, 0, 'Warm playback reported TLS open failures');
    assert.deepEqual(report.tlsDiagnostics, [], 'Cold or warm playback reported TLS negotiation errors');
    assert.deepEqual(report.guestWorkerExceptions, {}, 'Cold or warm playback reported uncaught guest worker exceptions');
    assert.equal(report.warmNativePlayback.softwareDecoderCreations, 0, 'Warm boot created a ByteVC1 software decoder');
    for (const [index, trace] of [report.video1DecoderTrace, report.video2DecoderTrace].entries()) {
      assert(trace.videoToolbox > 0 && trace.ffmpeg === 0,
        `Chrome did not use VideoToolbox hardware decoding for video ${index + 1}`);
    }
    assert([first, second].every(({ metrics }) => metrics.decoded > 0 && metrics.videoUploads > 0));
    assert(report.rateSettings.savedMsAfterConsent >= 0 &&
      report.rateSettings.normalizedSavedMsAfterConsent <= rateSettingsBudget,
      'Douyin did not save its rate settings within 45 normalized seconds of the consent tap');
    assert(report.javaJitCache?.warmHitRate >= 0.85,
      `Warm Java Wasm JIT cache hit rate was ${((report.javaJitCache?.warmHitRate ?? 0) * 100).toFixed(1)}%`);
    assert.deepEqual(report.errors, []);
    if (values.perf) {
      const perf = report.performance;
      assert(perf.decoderTrace.videoToolbox > 0 && perf.decoderTrace.ffmpeg === 0,
        'The 15-second interval did not use VideoToolbox exclusively');
      assert(perf.foregroundCpuPercent < 55, `Foreground thread CPU utilization was ${perf.foregroundCpuPercent}%`);
      assert(perf.foregroundTaskCpuP95Ms < 10, `Foreground task CPU p95 was ${perf.foregroundTaskCpuP95Ms} ms`);
      assert(perf.normalizedTickP95Ms < 10, `Contention-normalized tickAsync p95 was ${perf.normalizedTickP95Ms} ms`);
      assert.equal(perf.gcMajorCount, 0, 'Warm playback triggered a major GC');
      assert(perf.gcPauseMaxMs < 15, `Warm GC pause reached ${perf.gcPauseMaxMs} ms`);
      assert(perf.workers.length === 4 && perf.workers.every(worker => worker.instructions > 0),
        'All four workers must execute native instructions during the interval');
      assert.equal(perf.peakExecuting, 4, 'The four native workers did not execute concurrently');
      assert(perf.offloadedInstructionShare > .25, 'Native instruction offload was at most 25%');
      assert(perf.videoUploadsPerSecond >= minVideoUploadsPerSecond, 'Warm performance video upload rate was low');
      assert(perf.audioFramesPerSecond >= minAudioFramesPerSecond, 'Warm performance PCM frame rate was low');
      assert(perf.audioUnderrunFrames <= maxAudioUnderrunFrames, 'Warm performance audio underruns exceeded 10 ms');
    }
    console.log(JSON.stringify({ ...report, ok: true }, null, 2));
  } catch (error) {
    const failure = { error: error.message, lastPhase: last?.phase, lastActivity: last?.stats?.activity,
      lastLabels: last?.labels.map(label => label.text), lastMetrics: last?.stats && metrics(last.stats) };
    await stopDecoderTrace?.().catch(traceError => { report.decoderTraceError = traceError.message; });
    if (values.perf && warmBoot && !report.performance && (last?.stats?.videoUploads || last?.stats?.bitmap_uploads)) {
      await measureWarmPlayback().catch(perfError => { report.performanceError = perfError.message; });
    }
    if (report.cold && !report.warm && !warmBoot && report.errors.length === 0) {
      try {
        const saved = await evaluate('douyinTest.rateSettings()');
        await evaluate('douyinTest.app.close()');
        if (usesHardwareDecoder(saved)) await startDecoderTrace(report.decoderTrace, 'media,blink.user_timing');
        report.warm = await boot('warm');
      } catch (warmError) {
        report.warmBootError = warmError.message;
        report.warmBootPhase = last?.phase;
      } finally {
        if (stopDecoderTrace && report.warm) {
          const refreshFeed = warmFeedRefresh();
          await pressKey('F2', 113).catch(() => {});
          await waitFor('the first visible warm video from the saved settings',
            snapshot => snapshot.stats?.videoUploads > 0 && !hasBlockingPrompt(snapshot) && hasRecommendationFeed(snapshot.labels),
            async snapshot => { if (!await dismissBlockingDialog(snapshot)) await refreshFeed(snapshot); },
            { budget: Math.min(timeout, scaleTimeoutBudget(rateSettingsBudget, hostScale)), allowTimeout: true })
            .catch(warmError => { report.warmTimingError = warmError.message; });
        }
        await stopDecoderTrace?.().catch(traceError => { report.decoderTraceError = traceError.message; });
      }
    }
    console.error(JSON.stringify({ ...report, ...failure, ok: false }, null, 2));
    process.exitCode = 1;
  } finally {
    if (pageReady) await evaluate('globalThis.douyinTest?.app?.close()').catch(() => {});
    await browser?.close();
    await server?.close();
  }

  async function startDecoderTrace(trace, categories) {
    decoderTrace = trace;
    videoToolboxFrames.length = 0;
    await cdp.send('Tracing.start', { categories, transferMode: 'ReportEvents' }, undefined, 45_000);
    stopDecoderTrace = async () => {
      stopDecoderTrace = undefined;
      await endTrace();
      const kind = trace === report.coldDecoderTrace ? 'cold' : 'warm';
      const boot = report[kind];
      const clock = playbackMarks.get(playbackMarkPrefix + kind);
      if (boot && clock !== undefined && videoToolboxFrames.length) {
        const firstOutput = videoToolboxFrames.reduce((first, ts) => Math.min(first, ts), Infinity);
        boot.firstVideoToolboxOutputMs = boot.traceClockMs + (firstOutput - clock) / 1000;
        if (!trace.ffmpeg && boot.firstVideoMs !== undefined && boot.firstVideoMs >= boot.firstVideoToolboxOutputMs) {
          boot.firstVisibleVideoToolboxMs = boot.firstVideoMs;
        }
      }
      decoderTrace = undefined;
    };
  }

  async function endTrace() {
    const [, [result]] = await Promise.all([cdp.send('Tracing.end', {}, undefined, 45_000),
      once(cdp, 'Tracing.tracingComplete', { signal: AbortSignal.timeout(45_000) })]);
    assert(!result?.dataLossOccurred, 'Chrome dropped trace events');
    return result;
  }

  async function readPerformanceTrace(stream) {
    const events = [];
    const decoder = new TextDecoder();
    let header = '';
    let started = false;
    let depth = 0;
    let quoted = false;
    let escaped = false;
    let fragments = [];
    try {
      for (;;) {
        const page = await cdp.send('IO.read', { handle: stream, size: 1024 * 1024 });
        let data = page.base64Encoded ?
          decoder.decode(Buffer.from(page.data, 'base64'), { stream: !page.eof }) : page.data;
        if (!started) {
          header += data;
          const match = /"traceEvents"\s*:\s*\[/.exec(header);
          if (!match) {
            assert(!page.eof, 'Chrome omitted the trace events');
            continue;
          }
          data = header.slice(match.index + match[0].length);
          header = '';
          started = true;
        }
        let start = 0;
        for (let i = 0; i < data.length; ++i) {
          const character = data[i];
          if (!depth) {
            if (character === ']') return events;
            if (character === '{') {
              start = i;
              depth = 1;
            }
          } else if (quoted) {
            if (escaped) escaped = false;
            else if (character === '\\') escaped = true;
            else if (character === '"') quoted = false;
          } else if (character === '"') {
            quoted = true;
          } else if (character === '{') {
            ++depth;
          } else if (character === '}' && !--depth) {
            fragments.push(data.slice(start, i + 1));
            const event = fragments.join('');
            fragments = [];
            if (event.includes('RunTask') || event.includes('WA playback ') ||
                event.includes('WA foreground ') || event.includes('WA native pthread ') ||
                event.includes('MojoVideoDecoderService::OnDecoderOutput') || event.includes('FFmpegVideoDecoder')) {
              events.push(JSON.parse(event));
            }
          }
        }
        if (depth) fragments.push(data.slice(start));
        assert(!page.eof, 'Chrome truncated the trace events');
      }
    } finally {
      await cdp.send('IO.close', { handle: stream });
    }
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
      last = await evaluate(`({ time: ${clock}, timeOrigin: performance.timeOrigin,
        url: location.href, ready: globalThis.douyinTest?.firstFrameMs,
        phase: globalThis.douyinTest?.phase,
        isolated: crossOriginIsolated, stats: globalThis.douyinTest?.app?.stats(),
        labels: globalThis.douyinTest?.app?.labels() ?? [], errors: globalThis.douyinTest?.errors ?? [] })`);
      last.mark = mark;
      last.errors.forEach(captureError);
      const boot = report[warmBoot ? 'warm' : 'cold'];
      if (boot?.timeOrigin === last.timeOrigin && last.stats) {
        const { stats, labels } = last;
        if (stats.videoUploads > 0 && hasRecommendationFeed(labels) && !hasBlockingPrompt(last)) {
          boot.firstVideoMs ??= last.time;
        }
        if (!warmBoot && consentAt !== undefined) {
          if (stats.appDataRestoredFiles === 0) boot.firstGuestAppDataFlushes = stats.appDataFlushes;
          const settings = stats.douyinRateSettings;
          if (settings) {
            const key = usesHardwareDecoder(settings) ? 'liveHardwareRateSettings' : 'liveRateSettings';
            report[key] ??= {
              file: settings.name, decoder: settings.decoder,
              modifiedMsAfterConsent: settings.modified - consentAt,
              observedMsAfterConsent: stats.douyinRateSettingsObservedAt - consentAt,
            };
          }
          boot.restartMs ??= stats.douyinRestartMs;
          boot.checkpointMs ??= stats.douyinCheckpointMs;
          if (boot.restartMs !== undefined && stats.appDataRestoredFiles > 0) {
            boot.replacementBootMs ??= stats.bootMs;
            if (stats.presentedFrames > 0 && !stats.startupPending) boot.replacementFirstFrameMs ??= last.time;
          }
        }
      }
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
      lastPromptTap = -Infinity;
      guestLoginAttempt = undefined;
    }
    const url = new URL(douyinPage, server.origin);
    const previousDocument = last?.timeOrigin;
    if (kind === 'warm') {
      await send('Page.reload');
    } else {
      const { errorText } = await send('Page.navigate', { url: url.href });
      assert(!errorText, errorText);
    }
    pageReady = true;
    let state;
    try {
      state = await waitFor(`${kind} first frame from the official APK`, snapshot =>
        snapshot.url === url.href && snapshot.timeOrigin !== previousDocument && snapshot.ready && snapshot.stats && snapshot);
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
    assert.equal(stats.compositorWorker, true);
    assert.equal(stats.package, 'com.ss.android.ugc.aweme');
    assert.equal(stats.versionName, '41.3.0');
    assert.equal(stats.versionCode, 410301);
    assert.equal(stats.nativeAbi, 'arm64-v8a');
    assert.equal(stats.dexFiles, 54);
    assert.equal(stats.dexClasses, 570034);
    assert.equal(stats.appDataErrors, 0);
    const traceClockMs = await evaluate(`performance.mark(${JSON.stringify(playbackMarkPrefix + kind)}).startTime`);
    const result = report[kind] = { firstFrameMs: state.ready,
      firstVideoMs: stats.videoUploads > 0 && hasRecommendationFeed(state.labels) && !hasBlockingPrompt(state) ? state.time : undefined,
      timeOrigin: state.timeOrigin, traceClockMs, ...metrics(stats) };
    if (kind === 'warm') {
      assert(stats.appDataRestoredFiles > 0 && stats.appDataRestoredBytes > 0, 'Warm boot missed private app data');
      assert(stats.dexClassCacheHits > 0, 'Warm boot missed the OPFS DEX class index');
      assert(stats.jitCacheLoaded > 0 && stats.jitCacheHits > 0, 'Warm boot missed the IndexedDB JIT cache');
      assert(stats.javaTier1CacheLoaded > 0 && stats.javaTier1CacheHits > 0, 'Warm boot missed the Java Wasm JIT cache');
    } else assert.equal(stats.appDataRestoredFiles, 0, 'Cold boot restored private app data');
    return result;
  }

  function touch(type, point) {
    return send('Input.dispatchTouchEvent', { type, touchPoints: point
      ? [{ x: surfaceX() + point.x, y: surfaceY() + point.y, id: 0 }] : [] });
  }

  async function verifySidebar() {
    const tab = await waitFor('the recommendation feed before opening the sidebar', snapshot =>
      !hasBlockingPrompt(snapshot) && hasRecommendationFeed(snapshot.labels) &&
      snapshot.labels.findLast(({ text, y }) => text === '推荐' && y < height * .15), dismissBlockingDialog);
    const input = last.stats.inputEventsProcessed;
    await touch('touchStart', { x: 28, y: tab.y });
    await touch('touchEnd');
    const menu = await waitFor('the sidebar and its feature grid', ({ labels, stats }) => {
      if (!stats || stats.inputEventsProcessed < input + 2) return;
      const drawerRight = (stats.surfaceWidth || width) * .72;
      const visible = new Set(labels.filter(({ x }) => x < drawerRight).map(({ text }) => text));
      const gridItem = ['观看历史', '离线模式', '离线缓存', '稍后再看'].some(text => visible.has(text));
      const header = visible.has('设置') || visible.has('扫一扫');
      return header && visible.has('常用功能') && gridItem && [...visible];
    });
    report.sidebarLabels = menu;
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
    const { stats, time } = snapshot;
    if (!hasGuestLogin(snapshot)) {
      if (await dismissFeedPrompt(snapshot)) return true;
      if (!stats?.inputModal) return false;
      if (!snapshot.labels.length || stats.startupPending || hasPrivacyDialog(snapshot.labels)) return true;
      if (time - lastPromptTap >= 2000) {
        lastPromptTap = time;
        await evaluate('douyinTest.app.sendBack()');
      }
      return true;
    }
    if (!stats) return true;
    const activity = stats.activity;
    const previous = guestLoginAttempt?.activity === activity ? guestLoginAttempt : undefined;
    if (previous && (stats.inputEventsProcessed < previous.input || stats.drawnFrames <= previous.drawnFrames ||
        time - previous.time < 2000)) return true;

    // The full-screen activity can handle Back as soon as it is active.
    // For a sheet, use the rendered close control when it can be located.
    const tryClose = previous ? previous.action === 'back' : activity !== guestLoginActivity;
    const close = tryClose ? await guestLoginCloseControl() : null;
    const current = await evaluate('({ stats: douyinTest.app.stats(), labels: douyinTest.app.labels(), time: performance.now() })');
    if (current.stats?.activity !== activity || !hasGuestLogin(current)) return true;
    if (!close && previous?.action === 'back' && activity !== guestLoginActivity && !current.stats.inputModal) return true;
    const action = close ? 'close' : 'back';
    if (close) {
      await touch('touchStart', close);
      await touch('touchEnd');
    } else if (!await evaluate('douyinTest.app.sendBack()')) {
      return true;
    }
    guestLoginAttempt = { activity, action, time: current.time, input: current.stats.inputEventsProcessed + 2,
      drawnFrames: current.stats.drawnFrames };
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

  function warmFeedRefresh() {
    let lastRefreshMs = last.time;
    let refreshInput = last.stats.inputEventsProcessed;
    return async ({ labels, stats, time }) => {
      assert(!hasPrivacyDialog(labels), 'Warm boot requested privacy consent again');
      if (!stats || time - lastRefreshMs < 20_000 || stats.inputEventsProcessed < refreshInput ||
          stats.decoded > 0 || !hasRecommendationFeed(labels)) return;
      const retry = labels.some(({ text }) => networkErrors.has(text)) &&
        labels.find(({ text }) => text === '重试');
      // A restored feed can stay empty without showing a retry button.
      const pullToRefresh = !retry && !report.feedPullToRefresh && !stats.configured && !feedAuthor(labels);
      if (!retry && !pullToRefresh) return;
      lastRefreshMs = time;
      report.feedRefreshes = (report.feedRefreshes ?? 0) + 1;
      if (retry) {
        refreshInput = stats.inputEventsProcessed + 2;
        await touch('touchStart', retry);
        await touch('touchEnd');
      } else {
        report.feedPullToRefresh = true;
        refreshInput = stats.inputEventsProcessed + 3;
        await swipe(.32, .72);
      }
    };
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

  function tracePlayback({ startMark, mark }, trace = report.decoderTrace) {
    const start = playbackMarks.get(startMark);
    const end = playbackMarks.get(mark);
    assert(start < end, 'Chrome did not trace the playback sample interval');
    return {
      videoToolbox: videoToolboxFrames.filter(ts => ts >= start && ts <= end).length,
      ffmpeg: trace.ffmpeg,
    };
  }

  async function playback(description, hardwareEnabled, matches = () => true, onPending) {
    let start, firstImage, author;
    return waitFor(`sustained playback of ${description}`, async snapshot => {
      const { stats, labels } = snapshot;
      assert(!hasPrivacyDialog(labels), 'Warm boot requested privacy consent again');
      const currentAuthor = feedAuthor(labels);
      if (!currentAuthor || !stats || !matches(snapshot) || hasBlockingPrompt(snapshot) ||
          !hasRecommendationFeed(labels) || labels.some(({ text }) => networkErrors.has(text))) {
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
      const presented = stats.presented - start.stats.presented;
      const videoUploads = stats.videoUploads - start.stats.videoUploads;
      const bitmapUploads = stats.bitmap_uploads - start.stats.bitmap_uploads;
      const fps = (stats.presentedFrames - start.stats.presentedFrames) / elapsed;
      const motion = rgbDifference(firstImage.pixels, image.pixels);
      const videoUploadsPerSecond = videoUploads / elapsed;
      const audioFramesPerSecond = audioFrames / elapsed;
      const visible = hasVisiblePixels(firstImage.pixels) && hasVisiblePixels(image.pixels);
      const interval = { author, fps, p95FrameMs: stats.p95_frame_ms, elapsed, decoded, presented, videoUploads,
        bitmapUploads, audioFrames, audioUnderrunFrames, sampleRate: stats.audio_sample_rate,
        videoUploadsPerSecond, audioFramesPerSecond,
        rgbDifference: motion, visible, freeHeadroomBytes: stats.freeHeadroomBytes };
      // Record what played even when the settings response omits hardware flags.
      // The acceptance checks still require the WebCodecs path for both videos.
      const advancingVideo = decoded > 0 && presented > 0 && videoUploads > 0 || !hardwareEnabled && bitmapUploads > 0;
      if (visible && advancingVideo && audioFrames > 0 && fps >= 50 && motion > 5 &&
          videoUploadsPerSecond >= minVideoUploadsPerSecond && audioFramesPerSecond >= minAudioFramesPerSecond &&
          audioUnderrunFrames <= maxAudioUnderrunFrames) {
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

  async function measureWarmPlayback() {
    const foreground = [...foregroundSessions].at(-1);
    assert(foreground, 'Missing the foreground worker trace target');
    const inForeground = async expression => {
      const { result, exceptionDetails } = await cdp.send('Runtime.evaluate', {
        expression, returnByValue: true,
      }, foreground);
      if (exceptionDetails) throw new Error(exceptionDetails.exception?.description ?? exceptionDetails.text);
      return result.value;
    };
    const sample = mark => evaluate(`(performance.mark(${JSON.stringify(mark)}), {
      time: performance.now(), stats: douyinTest.app.stats()
    })`);
    const profilePath = values['cpu-profile'] && resolve(values['cpu-profile']);
    const tracePath = values['chrome-trace'] && resolve(values['chrome-trace']);
    const profiler = (method, params = {}, commandTimeout) =>
      cdp.send(`Profiler.${method}`, params, foreground, commandTimeout);

    await cdp.send('Tracing.start', {
      traceConfig: { includedCategories: ['toplevel', 'blink.user_timing', 'media'], excludedCategories: ['*'] },
      transferMode: 'ReturnAsStream',
    });
    const readTrace = stopDecoderTrace = async () => {
      stopDecoderTrace = undefined;
      const { stream } = await endTrace();
      assert(stream, 'Chrome omitted the performance trace stream');
      return readPerformanceTrace(stream);
    };
    await inForeground("performance.mark('WA foreground sample')");
    await Promise.allSettled([...pthreadSessions].map((session, index) =>
      cdp.send('Runtime.evaluate', { expression: `performance.mark('WA native pthread ${index}')` }, session)));
    if (profilePath) {
      await profiler('enable');
      await profiler('setSamplingInterval', { interval: 1000 });
      await profiler('start');
    }
    let before, after, startMark, endMark, tlsBefore, tlsAfter, foregroundMeasures, profile;
    try {
      for (let attempt = 1; ; ++attempt) {
        startMark = `WA playback start ${attempt}`;
        endMark = `WA playback end ${attempt}`;
        await inForeground(`globalThis.waDbtTiming = { ticks: [], pumps: [] };
          globalThis.waGcTiming = [];`);
        before = await sample(startMark);
        tlsBefore = report.warmNativePlayback.tlsOpenFailures;
        const end = performance.now() + 15_000;
        let blocked = false;
        while (performance.now() < end) {
          await delay(Math.min(500, end - performance.now()));
          const snapshot = await evaluate(`(() => {
            const stats = douyinTest.app.stats();
            return { stats: { inputModal: stats?.inputModal, activity: stats?.activity }, labels: douyinTest.app.labels() };
          })()`);
          if (hasBlockingPrompt(snapshot)) {
            blocked = true;
            break;
          }
        }
        if (!blocked) {
          after = await sample(endMark);
          break;
        }
        report.performanceModalInterruptions = (report.performanceModalInterruptions ?? 0) + 1;
        assert(report.performanceModalInterruptions < 3, 'Prompts repeatedly paused the performance interval');
        const paused = await waitFor('the playback prompt to close', snapshot =>
          !hasBlockingPrompt(snapshot) && snapshot.stats, dismissBlockingDialog, { budget: 10_000 });
        await waitFor('video and audio to resume after the playback prompt', snapshot => {
          const { stats } = snapshot;
          return !hasBlockingPrompt(snapshot) && stats?.audio_frames > paused.audio_frames &&
            (stats.videoUploads > paused.videoUploads || stats.bitmap_uploads > paused.bitmap_uploads);
        }, dismissBlockingDialog, { budget: 10_000 });
      }
      tlsAfter = report.warmNativePlayback.tlsOpenFailures;
      foregroundMeasures = await inForeground(`(() => {
        const timing = { ...globalThis.waDbtTiming, gcPauses: globalThis.waGcTiming };
        globalThis.waDbtTiming = globalThis.waGcTiming = undefined;
        return timing;
      })()`);
    } finally {
      if (profilePath) {
        try {
          ({ profile } = await profiler('stop', {}, 60_000));
        } finally {
          await profiler('disable');
        }
      }
    }
    const { ticks, pumps, gcPauses } = foregroundMeasures;
    const performanceTrace = await readTrace().catch(error => {
      report.performanceTraceError = error.message;
      return [];
    });
    if (profile) await writeFile(profilePath, JSON.stringify(profile));
    if (tracePath) await writeFile(tracePath, JSON.stringify({ traceEvents: performanceTrace }));

    const marker = name => performanceTrace.find(event => event.name === name);
    const start = marker(startMark)?.ts;
    const end = marker(endMark)?.ts;
    const measureThread = worker => analyzeTraceThread(performanceTrace, worker, start, end);
    const foregroundTrace = measureThread(marker('WA foreground sample'));
    const playbackDecoderTrace = newDecoderTrace();
    for (const event of performanceTrace) {
      if (!(event.ts >= start && event.ts < end)) continue;
      const decoder = tracedDecoder(event);
      if (decoder) ++playbackDecoderTrace[decoder];
    }
    const backgroundPthreads = performanceTrace.filter(event => event.name?.startsWith('WA native pthread '))
      .map(measureThread);
    if (!foregroundTrace.taskCount && !report.performanceTraceError)
      report.performanceTraceError = 'Missing the 15-second foreground CPU trace';
    ticks.sort((a, b) => a - b);
    pumps.sort((a, b) => a - b);
    const pauses = gcPauses.map(({ milliseconds }) => milliseconds).sort((a, b) => a - b);
    const gcMajorCount = gcPauses.filter(({ major }) => major).length;
    const elapsed = (after.time - before.time) / 1000;
    const beginning = before.stats.nativePool;
    const finish = after.stats.nativePool;
    const workers = finish?.workers?.map((worker, index) => {
      const previous = beginning?.workers?.[index];
      return { index, activeMsPerSecond: (worker.activeMs - (previous?.activeMs ?? 0)) / elapsed,
        instructions: worker.instructions - (previous?.instructions ?? 0),
        threads: Object.entries(worker.threads).map(([name, activity]) => ({
          name, activeMs: activity.activeMs - (previous?.threads?.[name]?.activeMs ?? 0),
          instructions: activity.instructions - (previous?.threads?.[name]?.instructions ?? 0),
        })).filter(thread => thread.activeMs > 0).sort((a, b) => b.activeMs - a.activeMs) };
    }) ?? [];
    const offloaded = workers.reduce((total, worker) => total + worker.instructions, 0);
    const foregroundInstructions = (finish?.foregroundInstructions ?? 0) - (beginning?.foregroundInstructions ?? 0);
    const videoUploadsDelta = after.stats.videoUploads - before.stats.videoUploads;
    const foregroundCpuMs = foregroundTrace.taskCount ? foregroundTrace.activeMsPerSecond * elapsed : undefined;
    const traceContention = Math.max(1, foregroundTrace.contentionRatio ?? 1);
    const tickP95Ms = quantile(ticks, .95);
    report.performance = {
      elapsed, foregroundCpuPercent: foregroundTrace.taskCount ? foregroundTrace.activeMsPerSecond / 10 : undefined,
      foregroundWallPercent: foregroundTrace.taskCount ? foregroundTrace.wallMsPerSecond / 10 : undefined,
      foregroundContentionRatio: foregroundTrace.contentionRatio,
      foregroundTdurCoverage: foregroundTrace.tdurCoverage,
      foregroundTaskCpuP50Ms: foregroundTrace.taskCpuP50Ms,
      foregroundTaskCpuP95Ms: foregroundTrace.taskCpuP95Ms,
      foregroundTaskCpuMaxMs: foregroundTrace.taskCpuMaxMs,
      foregroundCpuMsPerVideoFrame: foregroundCpuMs !== undefined && videoUploadsDelta > 0
        ? foregroundCpuMs / videoUploadsDelta : undefined,
      foregroundCpuMeasurement: foregroundTrace.measurement, foregroundTaskCount: foregroundTrace.taskCount,
      cpuProfile: profilePath, chromeTrace: tracePath,
      tickSamples: ticks.length, tickP50Ms: quantile(ticks, .5), tickP95Ms,
      normalizedTickP95Ms: tickP95Ms !== undefined ? tickP95Ms / Math.max(hostScale, traceContention) : undefined,
      pumpSamples: pumps.length, pumpP95Ms: quantile(pumps, .95), pumpMaxMs: pumps.at(-1),
      gcLiveStart: before.stats.gcLive, gcLiveEnd: after.stats.gcLive,
      freeHeadroomStartBytes: before.stats.freeHeadroomBytes, freeHeadroomEndBytes: after.stats.freeHeadroomBytes,
      gcMinorCount: gcPauses.length - gcMajorCount, gcMajorCount,
      gcImmediateCount: gcPauses.filter(({ immediate }) => immediate).length,
      gcPauseP95Ms: quantile(pauses, .95) ?? 0, gcPauseMaxMs: pauses.at(-1) ?? 0,
      compositorWorker: after.stats.compositorWorker, compositorFps: after.stats.avg_fps,
      compositorP95FrameMs: after.stats.p95_frame_ms,
      peakExecuting: finish?.peakExecuting, workers, workerBalance: summarizeWorkerBalance(workers),
      backgroundPthreads, offloadedInstructions: offloaded,
      offloadedInstructionShare: offloaded / (offloaded + foregroundInstructions),
      handoffs: Object.entries(finish?.handoffs ?? {}).map(([symbol, count]) => ({
        symbol, count: count - (beginning?.handoffs?.[symbol] ?? 0),
      })).filter(entry => entry.count).sort((a, b) => b.count - a.count),
      videoUploadsPerSecond: videoUploadsDelta / elapsed,
      bitmapUploadsPerSecond: (after.stats.bitmap_uploads - before.stats.bitmap_uploads) / elapsed,
      audioFramesPerSecond: (after.stats.audio_frames - before.stats.audio_frames) / elapsed,
      audioUnderrunFrames: after.stats.audio_underrun_frames - before.stats.audio_underrun_frames,
      tlsErrors: report.tlsDiagnostics.length,
      warmTlsOpenFailuresDuringMeasurement: tlsAfter - tlsBefore,
      decoderTrace: playbackDecoderTrace,
    };
    for (const worker of workers)
      worker.instructionShare = worker.instructions / (offloaded + foregroundInstructions);
    const { data } = await send('Page.captureScreenshot', { format: 'png', fromSurface: true });
    await mkdir(screenshotDir, { recursive: true });
    report.performance.screenshot = join(screenshotDir, 'p21_douyin_warm_performance.png');
    await writeFile(report.performance.screenshot, Buffer.from(data, 'base64'));

    const drawer = await waitFor('comments entry', snapshot => {
      const entry = snapshot.labels.find(({ text, x }) => /评论/.test(text) && x > width * .72);
      return entry && !hasGuestLogin(snapshot) && entry;
    }, undefined, { budget: 1500, allowTimeout: true });
    if (!drawer) {
      report.performance.comments = 'Entry unavailable';
      return;
    }
    await touch('touchStart', drawer);
    await touch('touchEnd');
    const comments = await waitFor('warm comment drawer', snapshot => {
      if (hasGuestLogin(snapshot)) return 'Login gated';
      if (snapshot.labels.some(({ text }) => /条评论|说点什么|暂无评论/.test(text))) return 'Opened';
    }, undefined, { budget: 6000, allowTimeout: true });
    report.performance.comments = comments ?? 'Drawer did not open';
    if (comments === 'Opened') {
      await swipe(.83, .49);
      await pressKey('Escape', 27);
      const closed = await waitFor('comment drawer closed', snapshot =>
        hasRecommendationFeed(snapshot.labels) &&
        !snapshot.labels.some(({ text }) => /条评论|说点什么|暂无评论/.test(text)),
      undefined, { budget: 6000, allowTimeout: true });
      report.performance.comments = closed ? 'Opened, scrolled and closed' : 'Opened and scrolled';
    }
  }

  async function save(number, screenshot) {
    await mkdir(screenshotDir, { recursive: true });
    const path = join(screenshotDir, `p21_douyin_feed${number}.png`);
    await writeFile(path, screenshot);
    return path;
  }
}

function metrics(stats) {
  const keys = ['preBootMs', 'bootCacheLoadMs', 'bootMs', 'dexLoadMs', 'loadedDexFiles', 'loadedDexBytes', 'dexClassCacheHits',
    'dexCacheHits', 'jitCacheHits', 'jitCacheLoaded', 'bootHeapEndBytes', 'wasmLinearBytes', 'freeHeadroomBytes',
    'appDataRestoredFiles', 'appDataRestoredBytes', 'appDataSavedFiles', 'appDataFlushes',
    'elfCacheHits', 'elfCacheMisses', 'elfCacheBytes',
    'javaTier1Attempts', 'javaTier1Compiles', 'javaTier1Calls', 'javaTier1Bytes', 'javaTier1CompileMs',
    'javaTier1ModuleCount', 'javaTier1CacheLoaded', 'javaTier1CacheHits', 'javaTier1CacheMisses',
    'gcLive', 'gcCollections', 'gcMinorCount', 'gcMajorCount', 'gcPauseP95Ms', 'gcPauseMaxMs',
    'nativeJitTier0Exits', 'nativeTier0Dispatches', 'nativeTier0Instructions', 'nativeJitUnitsInstalled', 'nativePool',
    'surfaceWidth', 'surfaceHeight',
    'backend', 'compositorWorker', 'avg_fps', 'p95_frame_ms', 'presentedFrames', 'configured', 'decoded', 'presented', 'videoUploads',
    'bitmap_uploads', 'errors', 'unsupported', 'input_dropped', 'audio_error',
    'audio_frames', 'audio_sample_rate', 'audio_underrun_frames', 'inputEventsProcessed'];
  return { ...Object.fromEntries(keys.map(key => [key, stats[key]])), jitEvictions: stats.bootProfile?.jitEvictions };
}

if (values.help) {
  console.log(`Run the live Douyin 41.3.0 feed in Chrome 158 with WebGPU.
  node run_chrome_e2e.mjs [--wasm-build DIR] [--host-build DIR] [--chrome BIN] [--headed]
       [--timeout MS] [--screenshot-dir DIR] [--width PX] [--height PX]
       [--perf [--cpu-profile FILE] [--chrome-trace FILE]]`);
} else {
  await run();
}
