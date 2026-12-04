self.addEventListener('message', ({ data: { script, endpoint } }) => {
  self.postMessage = endpoint.postMessage.bind(endpoint);
  // The port queues messages until the module has installed its worker handlers.
  void import(script).then(() => {
    const deliver = event => self.dispatchEvent(new MessageEvent(event.type, { data: event.data, ports: event.ports }));
    endpoint.onmessageerror = deliver;
    endpoint.onmessage = deliver;
  }, error => queueMicrotask(() => { throw error; }));
}, { once: true });
