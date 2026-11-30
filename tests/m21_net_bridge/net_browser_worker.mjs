import { createNetBridge } from '../../web/launcher/net_bridge.mjs';
import { loadGuest, openGuestStream, runDnsGuest, runHttpGuest } from './net_guest.mjs';

async function verifyNativeDnsSignal(bridge) {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const signal = new Int32Array(memory.buffer, 0, 1);
  const observed = bridge.clientSignal();
  if (!bridge.bindNativeClientSignal(memory, 0)) throw new Error('Could not publish network signals to Wasm');
  await bridge.waitForClientSignalAsync(observed, 5000);
  const bound = Atomics.load(signal, 0);
  if (!bound) throw new Error('Network worker did not bind the Wasm signal');
  memory.grow(1);
  const output = new Uint8Array(512);
  const request = bridge.startResolve('localhost', 0, 4);
  if (request < 0) throw new Error(`Could not start DNS request (${request})`);
  try {
    for (const until = performance.now() + 5000; performance.now() < until;) {
      const observed = bridge.clientSignal();
      bridge.pump();
      const length = bridge.readResolve(request, output);
      if (length !== undefined && length <= 0) throw new Error(`DNS reply failed (${length})`);
      if (length > 0 && Atomics.load(signal, 0) !== bound) return;
      await bridge.waitForClientSignalAsync(observed, until - performance.now());
    }
    throw new Error('Timed out waiting for the native DNS signal');
  } finally {
    bridge.finishResolve(request);
  }
}

self.onmessage = async ({ data }) => {
  let bridge, release;
  try {
    const [{ default: createModule }, response] = await Promise.all([
      import('/build/test_m21_net_bridge.mjs'), fetch('/build/libwa_m21_net.so'),
    ]);
    const module = await createModule();
    bridge = module.waNetBridge = createNetBridge();
    if (!await bridge.ready()) throw new Error('Browser network worker did not connect');
    await verifyNativeDnsSignal(bridge);
    release = loadGuest(module, new Uint8Array(await response.arrayBuffer()));
    const httpMs = runHttpGuest(module, data);
    const dns = runDnsGuest(module, data.dnsHost);
    const stream = openGuestStream(module, data.tlsPort);
    try {
      let queuedWrite = Promise.resolve();
      const writeError = new Promise((_, reject) => {
        self.onmessage = ({ data: bytes }) => {
          queuedWrite = queuedWrite.then(() => stream.write(bytes));
          void queuedWrite.catch(reject);
        };
      });
      self.postMessage({ httpMs, ...dns });
      const read = async () => {
        for (let bytes; (bytes = await stream.read()) !== null;)
          self.postMessage(bytes, [bytes.buffer]);
        self.postMessage({ eof: true });
      };
      await Promise.race([read(), writeError]);
    } finally {
      stream.close();
    }
  } catch (error) {
    self.postMessage({ error: error?.stack ?? String(error) });
  } finally {
    release?.();
    bridge?.close();
  }
};
