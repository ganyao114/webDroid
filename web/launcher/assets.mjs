export const buildUrl = new URL('../../build/', import.meta.url);
export const launcherName = 'Launcher3-upstream.apk';
export const systemUiName = 'SystemUI-upstream.apk';
export const cubeName = 'wa_cube_app.apk';
export const settingsName = 'Settings-upstream.apk';
export const frameworkDexName = 'aosp17_upstream_framework.dex';
export const frameworkArchiveName = 'aosp17_upstream_framework.jar';
export const fallbackDexName = 'aosp17_framework_core.dex';
export const resourcesName = 'framework-res.apk';
export const manifestName = 'launcher-assets.json';
export const apkStagingDirectory = 'wa-apk-stage-v1';
export const systemAppNames = [settingsName, 'DeskClock-upstream.apk', 'Browser2-upstream.apk',
  'Gallery2-upstream.apk', 'Music-upstream.apk'];

export async function loadAndroidSystem({
  base = buildUrl, largeApk = false, initialMemory, printErr, yieldForeground, waitForNetwork, wakeNativeWorkers,
} = {}) {
  const runtime = largeApk ? 'android_system_large.mjs' : 'android_system.mjs';
  const { default: createSystem } = await import(new URL(runtime, base).href);
  const locateFile = name => new URL(name, base).href;
  const options = { locateFile, printErr };
  if (initialMemory !== undefined) options.INITIAL_MEMORY = initialMemory;
  if (!yieldForeground || typeof WebAssembly.Suspending !== 'function' ||
      typeof WebAssembly.promising !== 'function')
    return createSystem(options);

  const workerCount = wakeNativeWorkers && globalThis.crossOriginIsolated && Atomics.waitAsync ? 4 : 0;
  if (workerCount) options.waDbtNativeWorkerCount = workerCount;
  const response = await fetch(locateFile(runtime.replace(/\.mjs$/, '.wasm')));
  if (!response.ok) throw new Error(`Could not load ${runtime} (HTTP ${response.status})`);
  const compiled = response.headers.get('content-type') === 'application/wasm'
    ? await WebAssembly.compileStreaming(response)
    : await WebAssembly.compile(await response.arrayBuffer());
  let nativeMemory;
  const module = await createSystem({ ...options, instantiateWasm(imports, receive) {
    for (const functions of Object.values(imports)) {
      // Emscripten minifies the Wasm import key in Release.
      for (const [key, value] of Object.entries(functions)) {
        if (value?.name === 'YieldForegroundToBrowser')
          functions[key] = new WebAssembly.Suspending(yieldForeground);
        else if (value?.name === 'WaitOnClientSignalAsync' && waitForNetwork)
          functions[key] = new WebAssembly.Suspending((observed, timeout, foreground, foregroundObserved) =>
            waitForNetwork(observed, timeout, foreground ? new Int32Array(nativeMemory.buffer) : undefined,
              foreground >>> 2, foregroundObserved));
        else if (value?.name === 'WaitOnNativeProgress' && workerCount)
          functions[key] = new WebAssembly.Suspending((word, observed, timeout) =>
            Atomics.waitAsync(new Int32Array(nativeMemory.buffer), word >>> 2, observed,
              timeout < 0 ? Infinity : timeout).value);
      }
    }
    return receive(new WebAssembly.Instance(compiled, imports), compiled);
  } });
  for (const name of ['_wa_system_app_tick_async', '_wa_system_app_pump_workers_async', '_wa_system_app_destroy_async']) {
    if (module[name]) module[name] = WebAssembly.promising(module[name]);
  }
  if (workerCount && module._wa_dbt_configure_native_workers) {
    nativeMemory = module.wasmMemory;
    module.waDbtNativeWake = wakeNativeWorkers;
    module._wa_dbt_configure_native_workers(workerCount);
  }
  return module;
}

export async function loadLauncherAssets({ base = buildUrl, signal } = {}) {
  async function get(name, optional = false) {
    const response = await fetch(new URL(name, base), { signal });
    if (response.ok) return response;
    if (optional && response.status === 404) return null;
    throw new Error(`Could not fetch ${name} (HTTP ${response.status})`);
  }
  async function bytes(name) {
    return new Uint8Array(await (await get(name)).arrayBuffer());
  }

  const configuration = await get(manifestName, true);
  const assets = configuration ? await configuration.json() : {};
  const names = [cubeName, ...systemAppNames];
  const [frameworkDex, fallbackDex, launcher, systemUi, resources, apks] = await Promise.all([
    bytes(assets.frameworkDex ?? frameworkDexName), bytes(fallbackDexName), bytes(launcherName), bytes(systemUiName),
    bytes(assets.resources ?? resourcesName),
    Promise.all(names.map(async name => ({ name, bytes: await bytes(name) }))),
  ]);
  return { frameworkDex, fallbackDex, launcher, systemUi, resources, apks, launcherSources: assets.launcherSources };
}
