import { Ring, WEBVIEW_TEXT_SIZE, WebViewAction, WebViewStatus, encoder } from './abi.mjs';

const protocol = 'wa-webview/1';
const localMediaTypes = new Map(Object.entries({
  css: 'text/css', js: 'text/javascript', svg: 'image/svg+xml', png: 'image/png',
  jpg: 'image/jpeg', jpeg: 'image/jpeg', webp: 'image/webp', gif: 'image/gif', ico: 'image/x-icon',
}));
const decoder = new TextDecoder();
const blankBase = 'about:blank';
const bridgeTimeout = 10_000;
const validInterface = name => typeof name === 'string' && /^[A-Za-z_$][\w$]*\.[A-Za-z_$][\w$]*$/.test(name) &&
  !name.split('.').some(part => ['__proto__', 'constructor', 'prototype'].includes(part));

async function replaceAsync(text, pattern, replace) {
  const parts = [];
  let end = 0;
  for (const match of text.matchAll(pattern)) {
    parts.push(text.slice(end, match.index), replace(...match));
    end = match.index + match[0].length;
  }
  parts.push(text.slice(end));
  return (await Promise.all(parts)).join('');
}

async function localDocument(readFile, id, source) {
  const bytes = await readFile?.(id, source);
  if (!bytes) throw new Error('WebView document is unavailable');
  const resource = async (reference, base, stylesheet = false) => {
    let url;
    try { url = new URL(reference, base); }
    catch { return reference; }
    if (url.protocol !== 'file:') return reference;
    const type = localMediaTypes.get(url.pathname.split('.').at(-1).toLowerCase());
    if (!type || (stylesheet && type === 'text/css')) return reference;
    const data = await readFile(id, url.href);
    if (!data) return reference;
    const content = type === 'text/css'
      ? encoder.encode(await replaceAsync(decoder.decode(data), /url\(\s*(["']?)([^()]*?)\1\s*\)/gi,
        async (match, quote, path) => `url(${quote}${await resource(path, url, true)}${quote})`))
      : data;
    return `data:${type};base64,${content.toBase64()}`;
  };
  return replaceAsync(decoder.decode(bytes), /\b(src|href|poster)(\s*=\s*)(["'])([^\n]+?)\3/gi,
    async (match, attribute, equals, quote, reference) =>
      attribute + equals + quote + await resource(reference, source) + quote);
}
const validRequest = id => Number.isInteger(id) && id > 0 && id <= 0xffffffff;

const escapeHtml = value => value.replaceAll('&', '&amp;').replaceAll('"', '&quot;').replaceAll('<', '&lt;');

function injectedDocument(document, state, html, base) {
  const template = document.createElement('template');
  template.innerHTML = html;
  const restricted = Boolean(template.content.querySelector('meta[http-equiv="Content-Security-Policy" i]'));
  state.title = template.content.querySelector('title')?.textContent ?? '';
  const options = JSON.stringify({ parentOrigin: document.location.origin, token: state.token,
    methods: [...state.interfaces] }).replaceAll('<', '\\u003c');
  const bootstrap = `<script>(() => {
    const protocol = ${JSON.stringify(protocol)}, bridgeTimeout = ${bridgeTimeout}, WEBVIEW_TEXT_SIZE = ${WEBVIEW_TEXT_SIZE};
    const validRequest = ${validRequest}, validInterface = ${validInterface}, serialize = ${serialize};
    (${installWebViewEndpoint})({ ...${options}, evaluate: source => (0, eval)(source) });
  })();</script>`;
  const preamble = `<base href="${escapeHtml(base)}"><meta name="referrer" content="no-referrer">${restricted ? '' : bootstrap}`;
  const doctype = /^\s*<!doctype[^>]*>/i.exec(html);
  const content = doctype ? doctype[0] + preamble + html.slice(doctype[0].length) : '<!doctype html>' + preamble + html;
  return { content, restricted };
}

// Iframes are DOM planes. The host uses the same origin/size as the canvas.
// A COEP require-corp parent needs embeddable documents and subresources.
// If web/workers/sw_corp.js supplies the headers, keep the iframe's COEP
// and use CORP cross-origin or CORS for assets served to its opaque origin.
export class BrowserIframeWebViewProvider {
  constructor(memory, requests, events, host, { methods = [], interfaces = [], readFile } = {}) {
    this.memory = memory;
    this.requests = new Ring(memory, requests, 16, 24 + WEBVIEW_TEXT_SIZE);
    this.events = new Ring(memory, events, 16, 16 + WEBVIEW_TEXT_SIZE);
    this.host = host;
    this.methods = new Set(methods);
    this.interfaces = interfaces;
    this.readFile = readFile;
    this.views = new Map();
    this.revision = 0;
    this.receiveHello = event => {
      const token = event.data?.token;
      if (event.origin !== 'null' || event.data?.protocol !== protocol || typeof token !== 'string') return;
      for (const state of this.views.values()) {
        if (token !== state.token || state.verified || event.source !== state.frame.contentWindow) continue;
        state.verified = true;
        if (state.loaded) this.connect(state);
        return;
      }
    };
    host.ownerDocument?.defaultView?.addEventListener?.('message', this.receiveHello);
  }

  report(id, status, request, value = '') {
    const bytes = encoder.encode(value);
    if (bytes.length > WEBVIEW_TEXT_SIZE) {
      return this.report(id, WebViewStatus.ERROR, request, 'Bridge payload exceeds capacity');
    }
    const slot = this.events.reserve();
    if (slot === -1) return false;
    const { view } = this.memory;
    const p = this.events.offset(slot);
    view.setUint32(p, status, true);
    view.setUint32(p + 4, id, true);
    view.setUint32(p + 8, request, true);
    view.setUint32(p + 12, bytes.length, true);
    this.memory.bytes.set(bytes, p + 16);
    this.events.publish();
    return true;
  }

  open(id, layerId, source) {
    const document = this.host.ownerDocument;
    const url = new URL(source, document.baseURI);
    const local = url.protocol === 'file:';
    const data = url.protocol === 'data:';
    const blank = url.href === blankBase;
    const http = url.protocol === 'https:' || url.protocol === 'http:';
    if (!local && !data && !blank && !http) {
      throw new Error('Unsupported WebView URL scheme');
    }
    const sameOrigin = http && url.origin === document.location.origin;
    const manual = sameOrigin && this.methods.size > 0;
    const inject = local || data || blank || sameOrigin && !manual;
    this.close(id);
    const frame = document.createElement('iframe');
    frame.title = 'Embedded WebView';
    frame.setAttribute('sandbox', 'allow-scripts allow-forms');
    frame.referrerPolicy = 'no-referrer';
    if (http && !sameOrigin && document.defaultView?.crossOriginIsolated) {
      // The worker needs an isolated window. External pages can load without sharing credentials.
      frame.credentialless = true;
    }
    Object.assign(frame.style, {
      position: 'absolute', top: '0', left: '0', transformOrigin: '0 0', border: '0',
      display: 'none', pointerEvents: 'auto',
    });
    const state = { id, layerId, frame, port: null, pending: [], outstanding: new Map(), manual,
      interfaces: new Set(this.interfaces.filter(validInterface)), bridgeUnavailable: !inject && !manual };
    this.views.set(id, state);
    ++this.revision;
    frame.addEventListener('load', () => {
      if (this.views.get(id) !== state) return;
      const withTitle = state.title ? `${source}\0${state.title}` : source;
      this.report(id, WebViewStatus.PAGE_LOADED, 0,
        encoder.encode(withTitle).length <= WEBVIEW_TEXT_SIZE ? withTitle : source);
      if (state.loaded) this.disconnect(state);
      else if (state.manual || state.verified) this.connect(state);
      state.loaded = true;
    });
    if (inject) {
      state.token = crypto.randomUUID();
      const load = async () => {
        if (local) return localDocument(this.readFile, id, source);
        if (blank) return '';
        const response = await fetch(url, { redirect: 'error', signal: AbortSignal.timeout(bridgeTimeout) });
        if (!response.ok) throw new Error('WebView document is unavailable');
        if (sameOrigin && (response.headers.has('content-security-policy') ||
            response.headers.has('x-frame-options'))) throw new Error('WebView document requires direct navigation');
        const mime = response.headers.get('content-type') ?? '';
        if (/^(text\/html|application\/xhtml\+xml)(?:;|$)/i.test(mime)) return response.text();
        if (data && /^text\/plain(?:;|$)/i.test(mime)) return `<pre>${escapeHtml(await response.text())}</pre>`;
        throw new Error('Unsupported WebView document type');
      };
      void load().then(html => {
        if (this.views.get(id) !== state) return;
        const { content, restricted } = injectedDocument(document, state, html, sameOrigin ? url.href : blankBase);
        if (restricted && sameOrigin) throw new Error('WebView document requires direct navigation');
        if (restricted) this.disconnect(state);
        frame.srcdoc = content;
        this.host.append(frame);
      }).catch(error => {
        if (this.views.get(id) !== state) return;
        if (sameOrigin) {
          this.disconnect(state);
          frame.src = url.href;
          this.host.append(frame);
          return;
        }
        this.close(id);
        this.report(id, WebViewStatus.ERROR, 0, error.message);
      });
    } else {
      frame.src = url.href;
      this.host.append(frame);
    }
    if (inject || manual) state.readyTimer = setTimeout(() => {
      if (!state.ready) this.disconnect(state);
    }, bridgeTimeout);
  }

  connect(state) {
    if (state.port || state.bridgeUnavailable) return;
    const { port1, port2 } = new MessageChannel();
    state.port = port1;
    port1.onmessage = ({ data }) => {
      if (state.port === port1) this.receive(state, data);
    };
    // An injected document proves the token before the port is transferred.
    state.frame.contentWindow?.postMessage({ protocol, injected: Boolean(state.token) }, '*', [port2]);
  }

  setInterfaces(id, names) {
    const state = this.views.get(id);
    if (!state || state.manual) return;
    state.interfaces = new Set(names.filter(validInterface));
    if (state.ready) state.port.postMessage({ type: 'interfaces', methods: [...state.interfaces] });
  }

  receive(state, data) {
    if (!data || typeof data !== 'object') return;
    const { id } = state;
    if (data.type === 'ready' && !state.ready && data.token === state.token) {
      state.ready = true;
      clearTimeout(state.readyTimer);
      if (!state.manual) state.port.postMessage({ type: 'interfaces', methods: [...state.interfaces] });
      this.report(id, WebViewStatus.READY, 0);
      for (const message of state.pending) {
        try { this.send(state, message); }
        catch (error) { this.failedRequest(state, message, error.message); }
      }
      state.pending.length = 0;
      return;
    }
    if (!state.ready || !validRequest(data.id)) return;
    if (data.type === 'eval-result' && state.outstanding.has(data.id)) {
      clearTimeout(state.outstanding.get(data.id));
      state.outstanding.delete(data.id);
      const json = data.ok ? typeof data.json === 'string' ? data.json : serialize(data.value) : 'null';
      const fits = json.length <= WEBVIEW_TEXT_SIZE && encoder.encode(json).length <= WEBVIEW_TEXT_SIZE;
      this.report(id, WebViewStatus.EVAL_RESULT, data.id, fits ? json : 'null');
    }
    if (data.type === 'interface') {
      const methods = state.manual ? this.methods : state.interfaces;
      if (!methods.has(data.method) || !Array.isArray(data.args)) {
        this.send(state, { type: 'reply', id: data.id, ok: false, value: 'Interface method unavailable' });
        return;
      }
      const payload = serialize({ method: data.method, args: data.args });
      if (payload === 'null' || payload.length > WEBVIEW_TEXT_SIZE || encoder.encode(payload).length > WEBVIEW_TEXT_SIZE ||
          !this.report(id, WebViewStatus.INTERFACE, data.id, payload)) {
        this.send(state, { type: 'reply', id: data.id, ok: false, value: 'Interface queue unavailable' });
      }
    }
  }

  send(state, message) {
    if (!state.ready) {
      if (state.bridgeUnavailable) throw new Error('WebView bridge unavailable');
      if (state.pending.length >= 16) throw new Error('WebView message queue is full');
      state.pending.push(message);
    } else {
      if (message.type === 'eval') {
        if (state.outstanding.size >= 16 || state.outstanding.has(message.id)) {
          throw new Error('WebView evaluation queue is full or request ID is in use');
        }
        state.outstanding.set(message.id, setTimeout(() => {
          state.outstanding.delete(message.id);
          this.report(state.id, WebViewStatus.EVAL_RESULT, message.id, 'null');
        }, bridgeTimeout));
      }
      state.port.postMessage(message);
    }
  }

  failedRequest(state, message, reason) {
    if (message.type === 'eval') this.report(state.id, WebViewStatus.EVAL_RESULT, message.id, 'null');
    else this.report(state.id, WebViewStatus.ERROR, message.id, reason);
  }

  disconnect(state) {
    state.port?.close();
    clearTimeout(state.readyTimer);
    for (const [request, timer] of state.outstanding) {
      clearTimeout(timer);
      this.report(state.id, WebViewStatus.EVAL_RESULT, request, 'null');
    }
    for (const message of state.pending.splice(0)) {
      if (message.type === 'eval') this.report(state.id, WebViewStatus.EVAL_RESULT, message.id, 'null');
    }
    state.outstanding.clear();
    state.port = null;
    state.ready = false;
    state.bridgeUnavailable = true;
  }

  close(id) {
    const state = this.views.get(id);
    if (!state) return;
    this.disconnect(state);
    this.views.delete(id);
    ++this.revision;
    state.frame.remove();
  }

  pump() {
    const m = this.memory;
    for (let p; (p = this.requests.peek());) {
      const action = m.u32(p), id = m.u32(p + 4), request = m.u32(p + 12);
      try {
        const text = m.utf8(p + 24, m.u32(p + 16));
        if (action === WebViewAction.OPEN) this.open(id, m.u32(p + 8), text);
        else if (action === WebViewAction.CLOSE) this.close(id);
        else {
          const state = this.views.get(id);
          if (!state) throw new Error('WebView is closed');
          if (action === WebViewAction.EVAL) this.send(state, { type: 'eval', id: request, source: text });
          if (action === WebViewAction.REPLY) {
            this.send(state, { type: 'reply', id: request, ok: true, value: JSON.parse(text) });
          }
        }
      } catch (error) {
        if (action === WebViewAction.EVAL) this.report(id, WebViewStatus.EVAL_RESULT, request, 'null');
        else this.report(id, WebViewStatus.ERROR, request, error.message);
      } finally {
        this.requests.consume();
      }
    }
  }

  layout(id, layerId, order, alpha, width, height, m, clipPath) {
    const state = this.views.get(id);
    if (!state || state.layerId !== layerId) return false;
    state.seen = true;
    const visible = alpha > 0 && width > 0 && height > 0;
    const old = state.geometry ??= new Float64Array(10).fill(NaN);
    if (old[6] === order && old[7] === alpha && old[8] === width && old[9] === height &&
        state.clipPath === clipPath && m.every((value, index) => value === old[index])) return visible;
    old.set(m);
    old[6] = order;
    old[7] = alpha;
    old[8] = width;
    old[9] = height;
    state.clipPath = clipPath;
    const [a, b, c, d, x, y] = m;
    Object.assign(state.frame.style, {
      display: visible ? 'block' : 'none', width: `${width}px`, height: `${height}px`,
      transform: `translate3d(${x}px, ${y}px, 0) matrix(${a}, ${b}, ${c}, ${d}, 0, 0)`,
      zIndex: String(order * 2 + 1), opacity: String(alpha), clipPath,
    });
    return visible;
  }

  finishLayout(inputModal = false) {
    const pointerEvents = inputModal ? 'none' : 'auto';
    for (const state of this.views.values()) {
      if (state.frame.style.pointerEvents !== pointerEvents) state.frame.style.pointerEvents = pointerEvents;
      if (!state.seen) {
        if (state.frame.style.display !== 'none') state.frame.style.display = 'none';
        state.clipPath = undefined;
      }
      state.seen = false;
    }
  }

  dispose() {
    for (const id of this.views.keys()) this.close(id);
    this.host.ownerDocument?.defaultView?.removeEventListener?.('message', this.receiveHello);
  }
}

function serialize(value) {
  try { return JSON.stringify(value ?? null) ?? 'null'; }
  catch { return 'null'; }
}

// The child opts in to script evaluation and can constrain the parent origin.
export function installWebViewEndpoint({
  parentOrigin, evaluate, onReady, token, methods = [], window = globalThis.window,
} = {}) {
  let port, serial = 0;
  const pending = new Map();
  const interfaces = new Map();

  function sendCall(id, call) {
    try {
      port.postMessage({ type: 'interface', id, method: call.method, args: call.args });
    } catch (error) {
      pending.delete(id);
      clearTimeout(call.timer);
      call.reject(error);
    }
  }

  function callAndroid(method, ...args) {
    if (!port && !token) return Promise.reject(new Error('WebView bridge is unavailable'));
    if (pending.size >= 16) return Promise.reject(new Error('WebView callback queue is full'));
    serial = (serial + 1) >>> 0 || 1;
    const id = serial;
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        pending.delete(id);
        reject(new Error('Native interface response timed out'));
      }, bridgeTimeout);
      const call = { method, args, resolve, reject, timer };
      pending.set(id, call);
      if (port) sendCall(id, call);
    });
  }

  function setInterfaces(names) {
    for (const [name, object] of interfaces) if (window[name] === object) delete window[name];
    interfaces.clear();
    for (const name of names.filter(validInterface)) {
      const [namespace, method] = name.split('.');
      let object = interfaces.get(namespace);
      if (!object) {
        if (namespace in window) continue;
        object = Object.create(null);
        Object.defineProperty(window, namespace, { value: object, configurable: true });
        interfaces.set(namespace, object);
      }
      Object.defineProperty(object, method, { value: (...args) => callAndroid(name, ...args), enumerable: true });
    }
  }

  const listener = event => {
    if (event.source !== window.parent || (parentOrigin && event.origin !== parentOrigin) ||
        event.data?.protocol !== protocol || Boolean(event.data.injected) !== Boolean(token) ||
        event.ports.length !== 1 || port) return;
    port = event.ports[0];
    port.onmessage = async ({ data }) => {
      if (data?.type === 'eval' && validRequest(data.id)) {
        try {
          if (!evaluate) throw new Error('Script evaluation is disabled');
          const json = serialize(await evaluate(data.source));
          port.postMessage({ type: 'eval-result', id: data.id, ok: true,
            json: json.length <= WEBVIEW_TEXT_SIZE ? json : 'null' });
        } catch {
          port.postMessage({ type: 'eval-result', id: data.id, ok: false });
        }
      } else if (data?.type === 'interfaces' && token && Array.isArray(data.methods)) {
        setInterfaces(data.methods);
      } else if (data?.type === 'reply' && pending.has(data.id)) {
        const { resolve, reject, timer } = pending.get(data.id);
        pending.delete(data.id);
        clearTimeout(timer);
        if (data.ok) resolve(data.value);
        else reject(new Error(String(data.value)));
      }
    };
    port.postMessage({ type: 'ready', token });
    for (const [id, call] of pending) sendCall(id, call);
    onReady?.();
  };
  window.addEventListener('message', listener);
  if (token) {
    setInterfaces(methods);
    window.parent.postMessage({ protocol, token }, parentOrigin);
  }
  return {
    callAndroid,
    dispose() {
      window.removeEventListener('message', listener);
      port?.close();
      port = null;
      setInterfaces([]);
      for (const { reject, timer } of pending.values()) {
        clearTimeout(timer);
        reject(new Error('WebView bridge closed'));
      }
      pending.clear();
    },
  };
}
