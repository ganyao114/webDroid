const bootstrapUrl = new URL('./hosted_worker.mjs', import.meta.url);

export function hostWorkers(port) {
  const workers = new Map();
  const terminate = id => {
    const worker = workers.get(id);
    workers.delete(id);
    worker?.terminate();
  };

  port.onmessage = ({ data: { id, script, name, credentials, endpoint } }) => {
    if (!endpoint) {
      terminate(id);
      return;
    }
    const reportError = ({ message, filename, lineno, colno }) => {
      port.postMessage({ id, error: { message, filename, lineno, colno } });
    };
    try {
      const worker = new Worker(bootstrapUrl, { type: 'module', name, credentials });
      workers.set(id, worker);
      worker.addEventListener('error', event => {
        event.preventDefault();
        reportError(event);
      });
      worker.postMessage({ script, endpoint }, [endpoint]);
    } catch (error) {
      terminate(id);
      endpoint.close();
      reportError(error);
    }
  };

  return () => {
    port.onmessage = null;
    port.close();
    for (const id of workers.keys()) terminate(id);
  };
}

export function connectWorkerHost(port) {
  const clients = new Map();
  let nextId = 0;
  port.onmessage = ({ data: { id, error } }) => {
    clients.get(id)?.dispatchEvent(new ErrorEvent('error', { ...error, cancelable: true }));
  };

  // Each helper exchanges messages and transferables directly with its caller.
  return function HostedWorker(url, { name, credentials } = {}) {
    const script = new URL(url, globalThis.location?.href).href;
    const { port1: client, port2: endpoint } = new MessageChannel();
    const id = ++nextId;
    port.postMessage({ id, script, name, credentials, endpoint }, [endpoint]);
    clients.set(id, client);
    client.terminate = () => {
      if (!clients.delete(id)) return;
      client.close();
      port.postMessage({ id });
    };
    client.addEventListener('error', event => client.onerror?.(event));
    client.start();
    return client;
  };
}
