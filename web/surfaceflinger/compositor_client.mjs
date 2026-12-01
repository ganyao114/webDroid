import { WorkerClient } from '../workers/worker_rpc.mjs';

const workerUrl = new URL('./compositor_worker.mjs', import.meta.url);

export class CompositorClient {
  constructor(canvas, { name, onFrame, onError }) {
    this.canvas = canvas;
    this.client = new WorkerClient(workerUrl, name);
    const { worker } = this.client;
    worker.addEventListener('message', ({ data }) => {
      if (data.type === 'error') onError(new Error(data.message));
      if (data.type === 'frame') {
        if (this.shutdown) {
          for (const { image } of data.overlays ?? []) image.close();
          return;
        }
        try { onFrame(data); }
        catch (error) { onError(error); }
      }
    });
    worker.addEventListener('error', event => onError(new Error(event.message)));
  }

  async prepare(backend, fonts) {
    const canvas = this.canvas.transferControlToOffscreen();
    return this.client.request('prepare', { canvas, backend, fonts }, [canvas, fonts]);
  }

  open(options) { return this.client.request('open', options); }
  start() { return this.client.request('start'); }
  stop() { return this.client.request('stop'); }
  resize(size) { return this.client.request('resize', { size }); }
  pixels() { return this.client.request('pixels'); }

  terminate() { this.client.close(); }

  close() {
    return this.shutdown ??= this.client.request('shutdown').finally(() => this.terminate());
  }
}

export class CompositorOutput {
  constructor(canvas, host, webview) {
    this.canvas = canvas;
    this.host = host;
    this.webview = webview;
    this.overlays = new Map();
  }

  present({ layout, inputModal, size, overlays }) {
    const { canvas, webview } = this;
    webview?.pump();
    if (webview && layout.length) {
      const rect = canvas.getBoundingClientRect();
      const sx = rect.width / size.width, sy = rect.height / size.height;
      for (const [id, layer, order, alpha, width, height, matrix, clipPath] of layout) {
        const [a, b, c, d, x, y] = matrix;
        webview.layout(id, layer, order, alpha, width, height,
          [sx * a, sy * b, sx * c, sy * d, sx * x, sy * y], clipPath);
      }
    }
    webview?.finishLayout(inputModal);
    if (!overlays || (!overlays.length && !this.overlays.size)) return;
    const active = new Set();
    for (const { plane, order, image } of overlays) {
      active.add(plane);
      let output = this.overlays.get(plane);
      if (!output) {
        output = canvas.ownerDocument.createElement('canvas');
        Object.assign(output.style, {
          position: 'absolute', inset: '0', width: '100%', height: '100%', objectFit: 'fill', pointerEvents: 'none',
        });
        this.host.append(output);
        this.overlays.set(plane, output);
      }
      output.style.zIndex = String(order);
      if (output.width !== image.width) output.width = image.width;
      if (output.height !== image.height) output.height = image.height;
      output.getContext('bitmaprenderer').transferFromImageBitmap(image);
    }
    for (const [plane, output] of this.overlays) {
      if (active.has(plane)) continue;
      output.remove();
      this.overlays.delete(plane);
    }
    canvas.style.opacity = active.has(0) ? '0' : '';
  }

  dispose() {
    this.webview?.dispose();
    for (const output of this.overlays.values()) output.remove();
    this.overlays.clear();
    this.canvas.style.opacity = '';
  }
}
