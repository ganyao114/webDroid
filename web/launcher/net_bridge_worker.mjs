import { BridgeState, FrameRing, Net, Signal, closeNetworkTransport, guestIdBit, readFrame, wake,
  wakeClient } from './net_bridge_protocol.mjs';

const webSocketHighWater = 512 * 1024;
// Datagram completions, including UDP_ERROR, wake the guest ring directly.
const advancesDns = frame => frame[0] === Net.DNS_RESULT || frame[0] === Net.ERROR;

export async function runNetworkWorker({ url, control, commands, events }, port = globalThis.self) {
  if (port === undefined && globalThis.process?.versions?.node)
    port = (await import('node:worker_threads')).parentPort;
  const signals = new Int32Array(control);
  const hosted = { outgoing: new FrameRing(commands), incoming: new FrameRing(events), pending: [] };
  let socket, guest, nativeSignal, nextChannel = 0, ended = false, guestPoolActive = false;
  const work = () => wake(signals, Signal.WORKER);
  const publish = (channel, dns) => {
    if (channel === guest) wake(guest.client, 0, 1);
    wakeClient(signals, dns ? nativeSignal : undefined, channel === hosted || !guestPoolActive);
  };
  const guestState = state => {
    if (!guest || Atomics.exchange(guest.state, 0, state) === state) return;
    wake(guest.work, 0);
    publish(guest, false);
  };
  const stop = () => {
    guestState(BridgeState.CLOSED);
    closeNetworkTransport(signals, nativeSignal);
  };
  const bindSignals = ({ data }) => {
    if (typeof data.guestPoolActive === 'boolean') guestPoolActive = data.guestPoolActive;
    if (data.guest) {
      const { memory, commands, events, capacity, work: word, client, state } = data.guest;
      const buffer = memory.buffer;
      const channel = guest = {
        outgoing: new FrameRing(buffer, commands, capacity), incoming: new FrameRing(buffer, events, capacity),
        work: new Int32Array(buffer, word, 1), client: new Int32Array(buffer, client, 1),
        state: new Int32Array(buffer, state, 1), pending: [],
      };
      guestState(Atomics.load(signals, Signal.STATE));
      void (async () => {
        while (guest === channel) {
          const observed = Atomics.load(channel.work, 0);
          if (Atomics.load(channel.state, 0) === BridgeState.CLOSED) {
            stop();
            break;
          }
          work(); // Commands may have arrived before the binding message.
          await Atomics.waitAsync(channel.work, 0, observed).value;
        }
      })();
    }
    const binding = data.nativeClientSignal;
    if (!binding) return;
    nativeSignal = new Int32Array(binding.memory.buffer, binding.address, 1);
    publish(hosted, true);
  };

  try {
    port?.addEventListener('message', bindSignals);
    port?.start?.();
    socket = new WebSocket(url);
    socket.binaryType = 'arraybuffer';
    socket.onopen = () => {
      if (Atomics.compareExchange(signals, Signal.STATE, BridgeState.STARTING, BridgeState.OPEN) ===
          BridgeState.STARTING) {
        work();
        guestState(BridgeState.OPEN);
        publish(hosted, false);
      }
    };
    socket.onerror = socket.onclose = () => {
      ended = true;
      work();
    };
    socket.onmessage = ({ data }) => {
      const frame = new Uint8Array(data);
      const message = readFrame(frame);
      const channel = message?.id >= guestIdBit ? guest : hosted;
      if (!message || !channel) {
        stop();
        return;
      }
      if (!channel.pending.length && channel.incoming.write(frame)) publish(channel, advancesDns(frame));
      else {
        channel.pending.push(frame);
        work();
      }
    };

    while (Atomics.load(signals, Signal.STATE) !== BridgeState.CLOSED) {
      const notified = Atomics.load(signals, Signal.WORKER);
      const channels = guest ? [hosted, guest] : [hosted];
      for (const channel of channels) {
        const { pending, incoming } = channel;
        let received = 0, dns = false;
        while (received < pending.length && incoming.write(pending[received])) {
          dns ||= advancesDns(pending[received++]);
        }
        if (received) {
          pending.splice(0, received);
          publish(channel, dns);
        }
      }
      if (!ended && socket.readyState === WebSocket.OPEN) {
        const drained = new Set();
        while (socket.bufferedAmount < webSocketHighWater) {
          const first = channels[nextChannel % channels.length];
          const other = channels.find(channel => channel !== first);
          const frame = first.outgoing.read();
          if (frame) {
            socket.send(frame);
            drained.add(first);
            ++nextChannel;
          } else {
            const fallback = other?.outgoing.read();
            if (!fallback) break;
            socket.send(fallback);
            drained.add(other);
          }
        }
        for (const channel of drained) publish(channel, false);
      }
      // WebSocket close follows its last message. Publish any frames that
      // arrived while the event ring was full before closing the transport.
      if ((ended && channels.every(channel => !channel.pending.length)) ||
          Atomics.load(signals, Signal.STATE) === BridgeState.CLOSED) break;
      // The socket needs its event loop while WASM waits on the other side.
      // WebSocket has no drain event, so check its bufferedAmount after backpressure.
      const retry = !ended && socket.bufferedAmount >= webSocketHighWater ? 2 : Infinity;
      await Atomics.waitAsync(signals, Signal.WORKER, notified, retry).value;
    }
  } finally {
    port?.removeEventListener('message', bindSignals);
    stop();
    socket?.close();
  }
}

if (typeof self !== 'undefined') {
  self.addEventListener('message', ({ data }) => {
    void runNetworkWorker(data).catch(error => console.error('Network bridge worker', error));
  }, { once: true });
}
