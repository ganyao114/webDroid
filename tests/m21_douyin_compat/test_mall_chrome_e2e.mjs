import assert from 'node:assert/strict';
import { join, resolve } from 'node:path';
import { setTimeout as delay } from 'node:timers/promises';
import { parseArgs } from 'node:util';

import { launchChrome } from '../../tools/chrome_harness/cdp_client.mjs';
import { startServer } from '../../tools/chrome_harness/serve.mjs';
import { defaultWasmBuild, douyinPage, stageM9Browser } from '../m9_launcher3_chrome_e2e/stage_browser.mjs';

const { values } = parseArgs({ options: {
  'wasm-build': { type: 'string' }, 'host-build': { type: 'string' },
  chrome: { type: 'string' }, headed: { type: 'boolean' }, timeout: { type: 'string' },
} });
const wasmBuild = resolve(values['wasm-build'] ?? defaultWasmBuild);
const stage = join(wasmBuild, 'launcher-browser');
const viewport = { width: 480, height: 800 };
const timeout = Number(values.timeout ?? 300_000);
assert(Number.isSafeInteger(timeout) && timeout > 0, 'Invalid --timeout');

const privacy = new Set(['个人信息保护指引', '用户协议及隐私保护']);
const mallLabels = new Set(['券后价', '大促价', '尖货新品', '购物车', '限时秒杀']);
const errors = new Set();
let browser, server, previous;
try {
  await stageM9Browser(stage, { wasmBuild, hostBuild: values['host-build'], includeDouyin: true });
  server = await startServer({ root: stage });
  browser = await launchChrome({ buildDir: wasmBuild, chromePath: values.chrome, headless: !values.headed });
  const { cdp } = browser;
  const { product } = await cdp.send('Browser.getVersion');
  assert.match(product, /^(?:Headless)?Chrome\/158\./);
  const { targetId } = await cdp.send('Target.createTarget', { url: 'about:blank' });
  const { sessionId } = await cdp.send('Target.attachToTarget', { targetId, flatten: true });
  const send = (method, params = {}) => cdp.send(method, params, sessionId);

  const observed = new Set([sessionId]);
  const attach = { autoAttach: true, waitForDebuggerOnStart: false, flatten: true,
    filter: [{ type: 'worker' }] };
  const report = message => errors.add(String(message));
  cdp.on('Target.attachedToTarget', ({ sessionId: worker }, parent) => {
    if (!observed.has(parent)) return;
    observed.add(worker);
    void (async () => {
      await cdp.send('Runtime.enable', {}, worker);
      await cdp.send('Target.setAutoAttach', attach, worker);
    })().catch(error => {
      if (observed.has(worker) && !error.message.endsWith('Session with given id not found.'))
        report(error.message);
    });
  });
  cdp.on('Target.detachedFromTarget', ({ sessionId: worker }) => observed.delete(worker));
  cdp.on('Runtime.exceptionThrown', ({ exceptionDetails }, session) => {
    if (observed.has(session)) report(exceptionDetails.exception?.description ?? exceptionDetails.text);
  });
  cdp.on('Runtime.consoleAPICalled', ({ type, args }, session) => {
    if (!observed.has(session)) return;
    const message = args.map(arg => arg.value ?? arg.description).join(' ');
    if (type === 'error' || type === 'assert' || /Uncaught guest (?:worker )?exception:|Aborted\(/.test(message))
      report(message);
  });
  cdp.on('Log.entryAdded', ({ entry }, session) => {
    if (session === sessionId && entry.level === 'error') report(entry.text);
  });
  cdp.on('Inspector.targetCrashed', (_, session) => {
    if (observed.has(session)) report('Chrome target crashed');
  });

  await send('Page.enable');
  await send('Runtime.enable');
  await send('Log.enable');
  await send('Inspector.enable');
  await send('Target.setAutoAttach', attach);
  await send('Emulation.setDeviceMetricsOverride', { ...viewport, deviceScaleFactor: 1, mobile: false });
  await send('Emulation.setTouchEmulationEnabled', { enabled: true, maxTouchPoints: 1 });
  const { errorText } = await send('Page.navigate', { url: new URL(douyinPage, server.origin).href });
  assert(!errorText, errorText);

  const deadline = performance.now() + timeout;
  let lastPrompt = -Infinity;
  let consent;

  async function evaluate(expression) {
    const result = await send('Runtime.evaluate', { expression, returnByValue: true, awaitPromise: true });
    assert(!result.exceptionDetails, result.exceptionDetails?.exception?.description ?? result.exceptionDetails?.text);
    return result.result.value;
  }

  async function tap({ x, y }) {
    await send('Input.dispatchTouchEvent', { type: 'touchStart', touchPoints: [{ x, y, id: 0 }] });
    await send('Input.dispatchTouchEvent', { type: 'touchEnd', touchPoints: [] });
  }

  const tab = (labels, text) => labels.findLast(label => label.text === text && label.y < viewport.height * .12);
  const hasHome = ({ labels }) => tab(labels, '推荐') &&
    labels.some(({ text, y }) => text === '首页' && y > viewport.height * .9);
  const hasFeed = snapshot => hasHome(snapshot) &&
    snapshot.labels.some(({ text, y }) => text.startsWith('@') && y > viewport.height * .5);
  const enteredHome = snapshot => snapshot.ready && hasHome(snapshot) &&
    (snapshot.stats.appDataRestoredFiles > 0 ||
     consent && consent.bootMs === snapshot.stats.bootMs && snapshot.stats.inputEventsProcessed >= consent.processed + 2);
  const hasMall = ({ labels }) => {
    const body = labels.filter(({ y }) => y > viewport.height * .12 && y < viewport.height * .92);
    const searchRow = labels.some(({ text, x, y }) => text === '搜索' && x > viewport.width * .65 &&
      y > viewport.height * .08 && y < viewport.height * .18);
    return (searchRow || body.some(({ text }) => mallLabels.has(text))) &&
      body.filter(({ text }) => text.includes('¥')).length >= 2;
  };
  async function dismissPrompt({ labels, stats }) {
    if (!stats) return false;
    const texts = new Set(labels.map(({ text }) => text));
    const isConsent = [...privacy].some(title => texts.has(title));
    const action = isConsent ? '同意' : texts.has('检测到更新') ? '以后再说'
      : texts.has('开启未成年人模式') ? '不再提醒' : undefined;
    if (performance.now() - lastPrompt < 2000) return false;
    const button = labels.findLast(({ text }) => text === action);
    const login = stats.activity === 'com.ss.android.ugc.aweme.account.business.login.DYLoginActivity';
    if (button) await tap(button);
    else if (login || stats.inputModal && !action) await evaluate('douyinTest.app.sendBack()');
    else return false;
    if (isConsent) consent = { bootMs: stats.bootMs, processed: stats.inputEventsProcessed };
    lastPrompt = performance.now();
    return true;
  }

  async function waitFor(description, predicate) {
    while (performance.now() < deadline) {
      previous = await evaluate(`({
        ready: globalThis.douyinTest?.firstFrameMs,
        stats: globalThis.douyinTest?.app?.stats(),
        labels: globalThis.douyinTest?.app?.labels() ?? [],
        errors: globalThis.douyinTest?.errors ?? [],
      })`);
      assert.deepEqual([...errors, ...previous.errors], [], description);
      assert(!previous.stats?.finishing, 'Douyin finished');
      if (previous.stats && !await dismissPrompt(previous) && !previous.stats.inputModal &&
          predicate(previous)) return previous;
      await delay(50);
    }
    throw new Error(`Timed out waiting for ${description}`);
  }

  const feed = await waitFor('the recommendation feed and the Mall tab', snapshot =>
    enteredHome(snapshot) && hasFeed(snapshot) && tab(snapshot.labels, '商城'));
  assert.equal(feed.stats.package, 'com.ss.android.ugc.aweme');
  assert.equal(feed.stats.versionName, '41.3.0');
  assert.equal(feed.stats.backend, 'webgpu');
  assert.equal(feed.stats.compositorWorker, true);

  async function selectTab(from, title, description, isRendered) {
    const button = tab(from.labels, title);
    assert(button, `Expected the ${title} tab`);
    const started = performance.now();
    await tap(button);
    const snapshot = await waitFor(description, current => {
      const { stats } = current;
      assert.equal(stats.bootMs, from.stats.bootMs, `Douyin reopened while waiting for ${description}`);
      return stats.inputEventsProcessed >= from.stats.inputEventsProcessed + 2 &&
        stats.drawnFrames > from.stats.drawnFrames && isRendered(current);
    });
    return { snapshot, elapsedMs: Math.round(performance.now() - started) };
  }

  async function openMall(from, description) {
    const result = await selectTab(from, '商城', description, snapshot => {
      const texts = new Set(snapshot.labels.map(({ text }) => text));
      assert(!(texts.has('网络异常') && texts.has('请刷新页面')), `${description} requested a refresh`);
      return hasMall(snapshot);
    });
    const { data } = await send('Page.captureScreenshot', { format: 'png', fromSurface: true });
    const colors = await evaluate(`(async () => {
      const image = await createImageBitmap(await (await fetch('data:image/png;base64,${data}')).blob());
      const canvas = new OffscreenCanvas(80, 96);
      const ctx = canvas.getContext('2d');
      ctx.drawImage(image, 0, image.height * .12, image.width, image.height * .8, 0, 0, 80, 96);
      image.close();
      const pixels = ctx.getImageData(0, 0, 80, 96).data;
      const colors = new Set();
      for (let i = 0; i < pixels.length; i += 4) {
        colors.add((pixels[i] << 16) | (pixels[i + 1] << 8) | pixels[i + 2]);
      }
      return colors.size;
    })()`);
    assert(colors > 32, 'Mall content has visible pixels');
    return { ...result, colors };
  }

  const cold = await openMall(feed, 'rendered Mall catalog and prices on the first tap');
  const firstReturn = await selectTab(cold.snapshot, '推荐', 'the recommendation feed after leaving Mall', hasFeed);
  const warm = await openMall(firstReturn.snapshot, 'rendered Mall catalog and prices on the second visit');
  const lastReturn = await selectTab(warm.snapshot, '推荐', 'the recommendation feed after the second visit', hasFeed);
  function reportMall(result) {
    return {
      elapsedMs: result.elapsedMs,
      labels: [...new Set(result.snapshot.labels.map(({ text }) => text)
        .filter(text => mallLabels.has(text) || text.includes('¥')))],
      colors: result.colors,
      frame: result.snapshot.stats.drawnFrames,
    };
  }
  console.log(JSON.stringify({
    chrome: product,
    cold: reportMall(cold),
    warm: reportMall(warm),
    recommendationMs: [firstReturn.elapsedMs, lastReturn.elapsedMs],
    recommendationFrame: lastReturn.snapshot.stats.drawnFrames,
    activity: lastReturn.snapshot.stats.activity,
    errors: [...errors, ...lastReturn.snapshot.errors],
  }));
} catch (error) {
  const { stats, labels, errors: appErrors } = previous ?? {};
  console.error(JSON.stringify({ activity: stats?.activity, finishing: stats?.finishing,
    frames: stats?.frames, input: stats?.inputEventsProcessed, labels: labels?.map(({ text }) => text),
    errors: [...errors, ...(appErrors ?? [])] }));
  throw error;
} finally {
  await browser?.close();
  await server?.close();
}
