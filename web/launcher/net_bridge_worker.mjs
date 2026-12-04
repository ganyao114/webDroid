import { BridgeState, FrameRing, Net, Signal, closeNetworkTransport, readFrame, wake,
  wakeClient } from './net_bridge_protocol.mjs';

const webSocketHighWater = 512 * 1024;
const advancesDns = frame => frame[0] === Net.DNS_RESULT || frame[0] === Net.ERROR;

export async function runNetworkWorker({ url, control, commands, events }, port = globalThis.self) {
  const signals = new Int32Array(control);
  const outgoing = new FrameRing(commands);
  const incoming = new FrameRing(events);
  const pending = [];
  let socket, nativeSignal, ended = false;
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
    socket.onerror = socket.onclose = () => {
      ended = true;
      work();
    };
    socket.onmessage = ({ data }) => {
      const frame = new Uint8Array(data);
      if (!readFrame(frame)) {
        stop();
        return;
      }
      if (!pending.length && incoming.write(frame)) publish(advancesDns(frame));
      else {
        pending.push(frame);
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
        moved = true;
      }
      if (received) pending.splice(0, received);
      if (!ended && socket.readyState === WebSocket.OPEN) {
        while (socket.bufferedAmount < webSocketHighWater) {
          const frame = outgoing.read();
          if (!frame) break;
          socket.send(frame);
          moved = true;
        }
      }
      if (moved) publish(dns);
      // WebSocket close follows its last message. Publish any frames that
      // arrived while the event ring was full before closing the transport.
      if ((ended && !pending.length) || Atomics.load(signals, Signal.STATE) === BridgeState.CLOSED) break;
      // The socket needs its event loop while WASM waits on the other side.
      // WebSocket has no drain event, so check its bufferedAmount after backpressure.
      const retry = !ended && socket.bufferedAmount >= webSocketHighWater ? 2 : Infinity;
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
