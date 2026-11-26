import { BridgeState, FrameRing, Signal, frameOverhead, maxConnections, readFrame, wake,
  windowBytes } from './net_bridge_protocol.mjs';

const webSocketHighWater = 512 * 1024;
const pendingLimit = maxConnections * windowBytes * 2;

export async function runNetworkWorker({ url, control, commands, events }) {
  const signals = new Int32Array(control);
  const outgoing = new FrameRing(commands);
  const incoming = new FrameRing(events);
  const pending = [];
  let queuedBytes = 0;
  let socket;
  const work = () => wake(signals, Signal.WORKER);
  const publish = () => wake(signals, Signal.CLIENT);
  const stop = () => {
    Atomics.store(signals, Signal.STATE, BridgeState.CLOSED);
    work();
    publish();
  };

  try {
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
      if (!pending.length && incoming.write(frame)) publish();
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
      while (received < pending.length && incoming.write(pending[received])) {
        queuedBytes -= pending[received++].byteLength + frameOverhead;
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
      if (moved) publish();
      if (Atomics.load(signals, Signal.STATE) === BridgeState.CLOSED) break;
      // The socket needs its event loop while WASM waits on the other side.
      // WebSocket has no drain event, so check its bufferedAmount after backpressure.
      const retry = socket.bufferedAmount >= webSocketHighWater ? 2 : Infinity;
      await Atomics.waitAsync(signals, Signal.WORKER, notified, retry).value;
    }
  } finally {
    stop();
    socket?.close();
  }
}

if (typeof self !== 'undefined') {
  self.addEventListener('message', ({ data }) => {
    void runNetworkWorker(data).catch(error => console.error('Network bridge worker', error));
  }, { once: true });
}
