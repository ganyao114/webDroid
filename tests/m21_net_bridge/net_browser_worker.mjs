import { createNetBridge } from '../../web/launcher/net_bridge.mjs';
import { loadGuest, openGuestStream, runDnsGuest, runHttpGuest } from './net_guest.mjs';

self.onmessage = async ({ data }) => {
  let bridge, release;
  try {
    const [{ default: createModule }, response] = await Promise.all([
      import('/build/test_m21_net_bridge.mjs'), fetch('/build/libwa_m21_net.so'),
    ]);
    const module = await createModule();
    bridge = module.waNetBridge = createNetBridge();
    if (!await bridge.ready()) throw new Error('Browser network worker did not connect');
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
