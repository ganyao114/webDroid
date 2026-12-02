import assert from 'node:assert/strict';
import { mkdtemp, rm } from 'node:fs/promises';
import { join } from 'node:path';
import { after, before, test } from 'node:test';

import { launchChrome } from '../../tools/chrome_harness/cdp_client.mjs';
import { startServer } from '../../tools/chrome_harness/serve.mjs';
import { defaultWasmBuild, douyinPage, stageM9Browser } from '../m9_launcher3_chrome_e2e/stage_browser.mjs';

let stage, server;
before(async () => {
  stage = await mkdtemp(join(defaultWasmBuild, 'douyin-startup-'));
  await stageM9Browser(stage, { includeDouyin: true });
  server = await startServer({ root: stage });
});
after(async () => {
  await server?.close();
  if (stage) await rm(stage, { recursive: true, force: true });
});

async function openPage(t, source) {
  const browser = await launchChrome({ buildDir: defaultWasmBuild });
  t.after(() => browser.close());
  const { cdp } = browser;
  const { targetId } = await cdp.send('Target.createTarget', { url: 'about:blank' });
  const { sessionId } = await cdp.send('Target.attachToTarget', { targetId, flatten: true });
  const send = (method, args) => cdp.send(method, args, sessionId);
  const errors = [];
  cdp.on('Runtime.consoleAPICalled', ({ type, args }, session) => {
    if (session === sessionId && type === 'error') errors.push(args[0]?.value);
  });
  await send('Page.enable');
  await send('Runtime.enable');
  if (source) await send('Page.addScriptToEvaluateOnNewDocument', { source });
  const resize = (width, height) => send('Emulation.setDeviceMetricsOverride', {
    width, height, deviceScaleFactor: 2, mobile: false,
  });
  await resize(1440, 900);
  const { errorText } = await send('Page.navigate', { url: new URL(douyinPage, server.origin).href });
  assert.ifError(errorText);
  return {
    errors, resize,
    waitFor: expression => cdp.waitFor(sessionId, expression, 60_000),
    async evaluate(expression) {
      const { result, exceptionDetails } = await send('Runtime.evaluate', {
        expression, awaitPromise: true, returnByValue: true,
      });
      assert(!exceptionDetails, exceptionDetails?.exception?.description ?? exceptionDetails?.text);
      return result.value;
    },
  };
}

test('a hidden foreground surface boots at its first visible size without cloning the staged APK handle',
  { timeout: 90_000 }, async t => {
    const page = await openPage(t, `
      addEventListener('DOMContentLoaded', () => { document.querySelector('#surface').hidden = true; });
      const post = Worker.prototype.postMessage;
      Worker.prototype.postMessage = function (message, ...transfer) {
        if (message?.args?.handle instanceof FileSystemFileHandle)
          throw new DOMException('OPFS handles cannot be cloned', 'DataCloneError');
        return post.call(this, message, ...transfer);
      };
      const Observer = ResizeObserver;
      ResizeObserver = class extends Observer {
        observe(target, ...args) {
          if (target.id === 'surface' && !target.clientWidth) window.observingHiddenSurface = true;
          super.observe(target, ...args);
        }
      };
    `);
    assert.equal(await page.waitFor('window.observingHiddenSurface || window.douyinTest?.errors[0]'), true);
    await page.resize(1920, 1080);
    await page.evaluate('document.querySelector("#surface").hidden = false');
    const state = await page.waitFor(`(() => {
      const t = window.douyinTest;
      if (!t.firstFrameMs && !t.errors.length) return;
      const { backend, surfaceWidth, surfaceHeight } = t.app.stats() ?? {};
      return { backend, surfaceWidth, surfaceHeight, dpr: devicePixelRatio, errors: t.errors };
    })()`);
    assert.deepEqual(state, { backend: 'webgpu', surfaceWidth: 608, surfaceHeight: 1080, dpr: 2, errors: [] });
    const pixels = await page.evaluate('douyinTest.app.pixels()');
    assert(pixels.distinct_colors > 1, 'Expected visible pixels in the restored surface');
    await page.evaluate('document.querySelector("#surface").hidden = true');
    await page.resize(1440, 900);
    await page.evaluate('new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve)))');
    await page.evaluate('document.querySelector("#surface").hidden = false');
    await page.waitFor('douyinTest.app.stats()?.surfaceWidth === 563 && douyinTest.app.stats()?.surfaceHeight === 900');
    assert.deepEqual(await page.evaluate('douyinTest.errors'), []);
    assert.equal(await page.evaluate('document.querySelector("#launch-error").hidden'), true);
    assert.deepEqual(page.errors, []);
  });

test('denied APK storage is reported in the page and in the console', { timeout: 90_000 }, async t => {
  const page = await openPage(t, `
    StorageManager.prototype.getDirectory = async () => {
      throw new DOMException('Site storage is disabled', 'UnknownError');
    };
  `);
  const message = await page.waitFor(`
    document.querySelector('#launch-error')?.hidden === false && document.querySelector('#launch-error').textContent
  `);
  assert.match(message, /Douyin could not start\. Browser file storage \(OPFS\) is unavailable/);
  assert.match(await page.evaluate('douyinTest.errors[0]'), /Browser file storage \(OPFS\) is unavailable/);
  assert(page.errors.includes('Douyin failed while starting foreground worker'));
});
