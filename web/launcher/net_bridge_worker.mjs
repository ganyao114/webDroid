import { BridgeState, FrameRing, Net, Signal, closeNetworkTransport, frameOverhead, maxConnections, readFrame, wake,
  wakeClient, windowBytes } from './net_bridge_protocol.mjs';

const webSocketHighWater = 512 * 1024;
const pendingLimit = maxConnections * windowBytes * 2;
const advancesDns = frame => frame[0] === Net.DNS_RESULT || frame[0] === Net.ERROR;

export async function runNetworkWorker({ url, control, commands, events }, port = globalThis.self) {
  const signals = new Int32Array(control);
  const outgoing = new FrameRing(commands);
  const incoming = new FrameRing(events);
  const pending = [];
  let queuedBytes = 0;
  let socket, nativeSignal;
  const work = () => wake(signals, Signal.WORKER);
  const publish = dns => wakeClient(signals, dns ? nativeSignal : undefined);
  const stop = () => closeNetworkTransport(signals, nativeSignal);
  const bindSignal = ({ data }) => {
    const binding = data.nativeClientSignal;
    if (!binding) return;
    nativeSignal = new Int32Array(binding.memory.buffer, binding.address, 1);
    publish(true);
  };

  try {
    port?.addEventListener('message', bindSignal);
    socket = new WebSocket(url);
    socket.binaryType = 'arraybuffer';
    socket.onopen = () => {
      if (Atomics.compareExchange(signals, Signal.STATE, BridgeState.STARTING, BridgeState.OPEN) ===
          BridgeState.STARTING) {
        work();
        publish();
      }
    };
    socket.onerror = socket.onclose = stop;
    socket.onmessage = ({ data }) => {
      const frame = new Uint8Array(data);
      if (!readFrame(frame) || queuedBytes + frame.byteLength + frameOverhead > pendingLimit) {
        stop();
        return;
      }
      if (!pending.length && incoming.write(frame)) publish(advancesDns(frame));
      else {
        pending.push(frame);
        queuedBytes += frame.byteLength + frameOverhead;
        work();
      }
    };

    while (Atomics.load(signals, Signal.STATE) !== BridgeState.CLOSED) {
      const notified = Atomics.load(signals, Signal.WORKER);
      let moved = false;
      let received = 0;
      let dns = false;
      while (received < pending.length && incoming.write(pending[received])) {
        const frame = pending[received++];
        dns ||= advancesDns(frame);
        queuedBytes -= frame.byteLength + frameOverhead;
        moved = true;
      }
      if (received) pending.splice(0, received);
      if (socket.readyState === WebSocket.OPEN) {
        while (socket.bufferedAmount < webSocketHighWater) {
          const frame = outgoing.read();
          if (!frame) break;
          socket.send(frame);
          moved = true;
        }
      }
      if (moved) publish(dns);
      if (Atomics.load(signals, Signal.STATE) === BridgeState.CLOSED) break;
      // The socket needs its event loop while WASM waits on the other side.
      // WebSocket has no drain event, so check its bufferedAmount after backpressure.
      const retry = socket.bufferedAmount >= webSocketHighWater ? 2 : Infinity;
      await Atomics.waitAsync(signals, Signal.WORKER, notified, retry).value;
    }
  } finally {
    port?.removeEventListener('message', bindSignal);
    stop();
    socket?.close();
  }
}

if (typeof self !== 'undefined') {
  self.addEventListener('message', ({ data }) => {
    void runNetworkWorker(data).catch(error => console.error('Network bridge worker', error));
  }, { once: true });
}
