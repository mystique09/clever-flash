// CleverFlash v0.4.0 — Pure-CleverLang WASM Browser Host (`web/app.mjs`)
// Zero bundlers, zero Node.js, zero Rust — pins immutable SWF meta + body in
// WASM linear memory, calls `clv_drop` on every transient frame envelope so
// WASM memory stays flat forever!
//
// v0.4.0 additions:
//   - 28-byte `CFFR` v3 envelope (`ioOutLen` at offset 24, graceful fallback for 24B/20B)
//   - 121-byte telemetry (`childSwfCount`, `pendingIoCount`)
//   - `cfStepFrameEx` (`lastCharCode`, `CFIO` v1 `ioInBytes`, `previewFlags`) + `cfInspectSwfSymbols`
//   - Live Browser `CFIO` v1 I/O Engine (`fetch()`, `WebSocket`, `localStorage` `.sol` LSO,
//     `ExternalInterface`, `navigateToURL`)
//   - Live interactive `TextField` typing & editing (Unicode/ASCII + Backspace/Delete/Enter/Arrows/Home/End/Ctrl+A)
//   - Preview Symbols toggle (`0` = Normal, `1` = Preview Symbols, `3` = Preview + Auto-Fit)
//   - Showcase #5 ("Phase 6 Full: MP3 + 9-Slice + TextField + Loader + AMF/LSO + BitmapData + Matrix3D + Convolution")

import { WebGL2FlashRenderer } from "./webgl2_renderer.mjs";

const f32Buf = new Float32Array(1);
const u32Buf = new Uint32Array(f32Buf.buffer);
const f32Bits = (v) => { f32Buf[0] = v; return u32Buf[0] >>> 0; };

const textDec = new TextDecoder();
const textEnc = new TextEncoder();

function allocBytes(ex, u8) {
  const h = ex.clv_bytes_new(BigInt(u8.byteLength));
  const ptr = ex.clv_bytes_data(h) >>> 0;
  if (u8.byteLength > 0) {
    new Uint8Array(ex.memory.buffer, ptr, u8.byteLength).set(u8);
  }
  return h;
}

function bytesToBase64(u8) {
  if (!u8 || u8.byteLength === 0) return "";
  let bin = "";
  const chunk = 0x8000;
  for (let i = 0; i < u8.byteLength; i += chunk) {
    const sub = u8.subarray(i, Math.min(i + chunk, u8.byteLength));
    bin += String.fromCharCode.apply(null, sub);
  }
  return btoa(bin);
}

function base64ToBytes(b64) {
  if (!b64) return new Uint8Array(0);
  const bin = atob(b64);
  const out = new Uint8Array(bin.length);
  for (let i = 0; i < bin.length; i++) out[i] = bin.charCodeAt(i) & 0xFF;
  return out;
}

// ---- `CFIO` v1 Binary Codec (Byte-for-Byte Match with `src/net/host_io.clvr`) ----

const CFIO_MAGIC = 0x4F494643; // "CFIO" LE
const CFIO_VERSION = 1;
const CFIO_DIR_REQ = 1;
const CFIO_DIR_RESP = 2;

const IO_HTTP_POST = 1;

const IO_SOCK_EV_CONNECT = 1;
const IO_SOCK_EV_DATA = 2;
const IO_SOCK_EV_CLOSE = 3;
const IO_SOCK_EV_ERROR = 4;

const IO_REQ_HTTP = 1;
const IO_REQ_SOCK_CONNECT = 2;
const IO_REQ_SOCK_SEND = 3;
const IO_REQ_SOCK_CLOSE = 4;
const IO_REQ_LSO_LOAD = 5;
const IO_REQ_LSO_SAVE = 6;
const IO_REQ_EXT_CALL = 7;
const IO_REQ_NAV_URL = 8;

const IO_RESP_HTTP = 1;
const IO_RESP_SOCK_EVENT = 2;
const IO_RESP_LSO_DATA = 3;
const IO_RESP_EXT_RESULT = 4;

export function decodeCfioRequests(bytes) {
  const out = [];
  if (!bytes || bytes.byteLength < 10) return out;
  const dv = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  let pos = 0;
  let ok = true;

  const readU8 = () => {
    if (!ok || pos + 1 > bytes.byteLength) { ok = false; pos = bytes.byteLength; return 0; }
    return dv.getUint8(pos++);
  };
  const readU16 = () => {
    if (!ok || pos + 2 > bytes.byteLength) { ok = false; pos = bytes.byteLength; return 0; }
    const v = dv.getUint16(pos, true);
    pos += 2;
    return v;
  };
  const readU32 = () => {
    if (!ok || pos + 4 > bytes.byteLength) { ok = false; pos = bytes.byteLength; return 0; }
    const v = dv.getUint32(pos, true);
    pos += 4;
    return v;
  };
  const readStr32 = () => {
    const n = readU32();
    if (!ok || n > bytes.byteLength - pos) { ok = false; pos = bytes.byteLength; return ""; }
    const s = n === 0 ? "" : textDec.decode(bytes.subarray(pos, pos + n));
    pos += n;
    return s;
  };
  const readBytes32 = () => {
    const n = readU32();
    if (!ok || n > bytes.byteLength - pos) { ok = false; pos = bytes.byteLength; return new Uint8Array(0); }
    const slice = n === 0 ? new Uint8Array(0) : new Uint8Array(bytes.subarray(pos, pos + n));
    pos += n;
    return slice;
  };

  const magic = readU32();
  const ver = readU8();
  const dir = readU8();
  const count = readU32();
  if (!ok || magic !== CFIO_MAGIC || ver !== CFIO_VERSION || dir !== CFIO_DIR_REQ) return out;

  for (let i = 0; i < count && ok && pos < bytes.byteLength; i++) {
    const kind = readU8();
    if (!ok || kind < IO_REQ_HTTP || kind > IO_REQ_NAV_URL) break;
    if (kind === IO_REQ_HTTP) {
      const reqId = readU32();
      const method = readU8();
      const ownerKind = readU8();
      const ownerObjId = readU32();
      const url = readStr32();
      const contentType = readStr32();
      const body = readBytes32();
      if (ok) out.push({ kind, reqId, method, ownerKind, ownerObjId, url, contentType, body });
    } else if (kind === IO_REQ_SOCK_CONNECT) {
      const reqId = readU32();
      const isXml = readU8();
      const ownerObjId = readU32();
      const host = readStr32();
      const port = readU16();
      if (ok) out.push({ kind, reqId, isXml, ownerObjId, host, port });
    } else if (kind === IO_REQ_SOCK_SEND) {
      const reqId = readU32();
      const isXml = readU8();
      const ownerObjId = readU32();
      const payload = readBytes32();
      if (ok) out.push({ kind, reqId, isXml, ownerObjId, payload });
    } else if (kind === IO_REQ_SOCK_CLOSE) {
      const reqId = readU32();
      const isXml = readU8();
      const ownerObjId = readU32();
      if (ok) out.push({ kind, reqId, isXml, ownerObjId });
    } else if (kind === IO_REQ_LSO_LOAD) {
      const reqId = readU32();
      const ownerObjId = readU32();
      const name = readStr32();
      const localPath = readStr32();
      if (ok) out.push({ kind, reqId, ownerObjId, name, localPath });
    } else if (kind === IO_REQ_LSO_SAVE) {
      const reqId = readU32();
      const name = readStr32();
      const localPath = readStr32();
      const solBytes = readBytes32();
      if (ok) out.push({ kind, reqId, name, localPath, solBytes });
    } else if (kind === IO_REQ_EXT_CALL) {
      const reqId = readU32();
      const fnName = readStr32();
      const argsJson = readStr32();
      if (ok) out.push({ kind, reqId, fnName, argsJson });
    } else if (kind === IO_REQ_NAV_URL) {
      const url = readStr32();
      const winTarget = readStr32();
      if (ok) out.push({ kind, url, window: winTarget });
    }
  }
  return out;
}

export function encodeCfioResponses(resps) {
  if (!resps || resps.length === 0) return new Uint8Array(0);
  const prepared = [];
  let totalBytes = 10;

  for (const r of resps) {
    if (!r || r.kind < IO_RESP_HTTP || r.kind > IO_RESP_EXT_RESULT) continue;
    if (r.kind === IO_RESP_HTTP) {
      const urlBytes = textEnc.encode(r.finalUrl || "");
      const bodyBytes = r.body instanceof Uint8Array ? r.body : new Uint8Array(0);
      totalBytes += 1 + 4 + 1 + 4 + 2 + 1 + 4 + urlBytes.byteLength + 4 + bodyBytes.byteLength;
      prepared.push({ kind: IO_RESP_HTTP, r, urlBytes, bodyBytes });
    } else if (r.kind === IO_RESP_SOCK_EVENT) {
      const payBytes = r.payload instanceof Uint8Array ? r.payload : new Uint8Array(0);
      totalBytes += 1 + 4 + 1 + 4 + 1 + 4 + payBytes.byteLength;
      prepared.push({ kind: IO_RESP_SOCK_EVENT, r, payBytes });
    } else if (r.kind === IO_RESP_LSO_DATA) {
      const solBytes = r.solBytes instanceof Uint8Array ? r.solBytes : new Uint8Array(0);
      totalBytes += 1 + 4 + 4 + 1 + 4 + solBytes.byteLength;
      prepared.push({ kind: IO_RESP_LSO_DATA, r, solBytes });
    } else if (r.kind === IO_RESP_EXT_RESULT) {
      const resBytes = textEnc.encode(r.resultStr || "");
      totalBytes += 1 + 4 + 1 + 4 + resBytes.byteLength;
      prepared.push({ kind: IO_RESP_EXT_RESULT, r, resBytes });
    }
  }

  if (prepared.length === 0) return new Uint8Array(0);

  const out = new Uint8Array(totalBytes);
  const dv = new DataView(out.buffer);
  let pos = 0;

  const pushU8 = (v) => { dv.setUint8(pos++, v & 0xFF); };
  const pushU16 = (v) => { dv.setUint16(pos, v & 0xFFFF, true); pos += 2; };
  const pushU32 = (v) => { dv.setUint32(pos, v >>> 0, true); pos += 4; };
  const pushBytes32 = (b) => {
    pushU32(b.byteLength);
    if (b.byteLength > 0) { out.set(b, pos); pos += b.byteLength; }
  };

  pushU32(CFIO_MAGIC);
  pushU8(CFIO_VERSION);
  pushU8(CFIO_DIR_RESP);
  pushU32(prepared.length);

  for (const item of prepared) {
    const r = item.r;
    pushU8(item.kind);
    if (item.kind === IO_RESP_HTTP) {
      pushU32(r.reqId || 0);
      pushU8(r.ownerKind || 0);
      pushU32(r.ownerObjId || 0);
      pushU16(r.statusCode || 0);
      pushU8(r.ok ? 1 : 0);
      pushBytes32(item.urlBytes);
      pushBytes32(item.bodyBytes);
    } else if (item.kind === IO_RESP_SOCK_EVENT) {
      pushU32(r.reqId || 0);
      pushU8(r.isXml ? 1 : 0);
      pushU32(r.ownerObjId || 0);
      pushU8(r.evKind || 0);
      pushBytes32(item.payBytes);
    } else if (item.kind === IO_RESP_LSO_DATA) {
      pushU32(r.reqId || 0);
      pushU32(r.ownerObjId || 0);
      pushU8(r.found ? 1 : 0);
      pushBytes32(item.solBytes);
    } else if (item.kind === IO_RESP_EXT_RESULT) {
      pushU32(r.reqId || 0);
      pushU8(r.ok ? 1 : 0);
      pushBytes32(item.resBytes);
    }
  }
  return out;
}

// ---- Live Browser `CFIO` v1 Host Engine ------------------------------------

function resolveExternalCallable(path) {
  if (typeof window === "undefined" || !path) return null;
  if (typeof window[path] === "function") {
    return { fn: window[path], thisArg: window };
  }
  const parts = String(path).split(".");
  let parent = window;
  let cur = window;
  for (const seg of parts) {
    if (cur == null || !seg) return null;
    parent = cur;
    cur = cur[seg];
  }
  return typeof cur === "function" ? { fn: cur, thisArg: parent } : null;
}

function tryPredecodeEmbeddedHostPayload(swfBodyBytes) {
  const bridge = typeof window !== "undefined" ? window.CleverFlashHostBridge : null;
  if (!bridge || typeof bridge.isAvailable !== "function" || !bridge.isAvailable() ||
      typeof bridge.canDecodePayload !== "function" || typeof bridge.decodePayloadBytes !== "function") {
    return "";
  }
  if (!swfBodyBytes || swfBodyBytes.byteLength < 32) return "";
  const dv = new DataView(swfBodyBytes.buffer, swfBodyBytes.byteOffset, swfBodyBytes.byteLength);
  const hasSwfHdr =
    (swfBodyBytes[0] === 0x46 || swfBodyBytes[0] === 0x43 || swfBodyBytes[0] === 0x5A) &&
    swfBodyBytes[1] === 0x57 &&
    swfBodyBytes[2] === 0x53;
  const rectOff = hasSwfHdr ? 8 : 0;
  const nbits = swfBodyBytes[rectOff] >>> 3;
  const rectBytes = Math.ceil((5 + 4 * nbits) / 8);
  let pos = rectOff + rectBytes + 4;
  while (pos + 2 <= swfBodyBytes.byteLength) {
    const tagCodeAndLen = dv.getUint16(pos, true);
    pos += 2;
    const tagCode = tagCodeAndLen >>> 6;
    let tagLen = tagCodeAndLen & 0x3F;
    if (tagLen === 0x3F) {
      if (pos + 4 > swfBodyBytes.byteLength) break;
      tagLen = dv.getUint32(pos, true);
      pos += 4;
    }
    if (tagCode === 0 || pos + tagLen > swfBodyBytes.byteLength) break;
    if (tagCode === 87 && tagLen > 16) {
      const binSlice = swfBodyBytes.subarray(pos + 6, pos + tagLen);
      if (bridge.canDecodePayload(binSlice)) {
        try {
          const res = bridge.decodePayloadBytes(binSlice);
          if (res && res.output && res.output.byteLength > 0) {
            return bytesToBase64(res.output);
          }
        } catch {}
      }
    }
    pos += tagLen;
  }
  return "";
}

export function parseSocketProxySpec(spec) {
  if (!spec) return [];
  const normalizeList = (arr) => {
    const out = [];
    for (const item of arr) {
      if (!item || typeof item !== "object") continue;
      const proxyUrl = String(item.proxyUrl || item.url || "").trim();
      if (!proxyUrl) continue;
      const host = String(item.host || "*").trim() || "*";
      const rawPort = item.port;
      const port = (rawPort === undefined || rawPort === null || rawPort === "" || rawPort === "*")
        ? 0
        : (Number(rawPort) & 0xFFFF);
      out.push({ host, port, proxyUrl });
    }
    return out;
  };
  if (Array.isArray(spec)) return normalizeList(spec);
  if (typeof spec === "object") return normalizeList([spec]);
  if (typeof spec !== "string") return [];
  const trimmed = spec.trim();
  if (!trimmed) return [];
  if (trimmed.startsWith("[") || trimmed.startsWith("{")) {
    try {
      const parsed = JSON.parse(trimmed);
      return normalizeList(Array.isArray(parsed) ? parsed : [parsed]);
    } catch {
      return [];
    }
  }
  const out = [];
  for (const rawPart of trimmed.split(/[;,]/)) {
    const part = rawPart.trim();
    if (!part) continue;
    if (/^wss?:\/\//i.test(part)) {
      out.push({ host: "*", port: 0, proxyUrl: part });
      continue;
    }
    const eq = part.indexOf("=");
    if (eq <= 0) {
      continue;
    }
    const lhs = part.slice(0, eq).trim();
    const proxyUrl = part.slice(eq + 1).trim();
    if (!proxyUrl) continue;
    let host = lhs || "*";
    let port = 0;
    if (lhs.startsWith("[")) {
      const rb = lhs.indexOf("]");
      if (rb > 0) {
        host = lhs.slice(1, rb);
        if (lhs[rb + 1] === ":") port = Number(lhs.slice(rb + 2)) & 0xFFFF;
      }
    } else {
      const colon = lhs.lastIndexOf(":");
      if (colon > 0) {
        const portStr = lhs.slice(colon + 1).trim();
        host = lhs.slice(0, colon).trim() || "*";
        port = (portStr === "*" || portStr === "") ? 0 : (Number(portStr) & 0xFFFF);
      }
    }
    out.push({ host, port, proxyUrl });
  }
  return out;
}

export function resolveSocketProxyUrl(rules, host, port) {
  if (!Array.isArray(rules) || rules.length === 0) return null;
  const reqHost = String(host || "").trim().toLowerCase();
  const reqPort = Number(port || 0) & 0xFFFF;
  for (const rule of rules) {
    if (!rule || !rule.proxyUrl) continue;
    const rHost = String(rule.host || "*").trim().toLowerCase();
    const rPort = Number(rule.port || 0) & 0xFFFF;
    const hostOk =
      rHost === "*" ||
      rHost === reqHost ||
      (rHost.startsWith("*.") && reqHost.endsWith(rHost.slice(1)) && reqHost.length > rHost.length - 1);
    const portOk = rPort === 0 || rPort === reqPort;
    if (hostOk && portOk) {
      const rawUrl = String(rule.proxyUrl);
      const hasTemplate = /\{host\}|\{port\}/i.test(rawUrl);
      let outUrl = rawUrl
        .replace(/\{host\}/gi, encodeURIComponent(String(host || "").trim()))
        .replace(/\{port\}/gi, String(reqPort));
      if (!hasTemplate && rHost === "*" && !/[?&]host=/i.test(outUrl) && reqHost && reqPort > 0) {
        const sep = outUrl.includes("?") ? "&" : "?";
        outUrl = `${outUrl}${sep}host=${encodeURIComponent(String(host || "").trim())}&port=${reqPort}`;
      }
      return outUrl;
    }
  }
  return null;
}

export function createWebSocketTransport(getProxyRules) {
  return {
    connect(req, callbacks) {
      const host = String(req.host || "").trim();
      const port = Number(req.port || 0) & 0xFFFF;
      const rules = typeof getProxyRules === "function" ? getProxyRules() : (getProxyRules || []);
      let wsUrl = resolveSocketProxyUrl(rules, host, port);
      if (!wsUrl) {
        wsUrl = host;
        if (!/^wss?:\/\//i.test(wsUrl)) {
          const useTls =
            !!req.useTls ||
            (typeof window !== "undefined" && window.location && window.location.protocol === "https:") ||
            port === 443;
          const proto = useTls ? "wss://" : "ws://";
          wsUrl = port > 0 ? `${proto}${host}:${port}` : `${proto}${host}`;
        }
      }

      let closed = false;
      let errored = false;
      let sendQueue = [];
      let ws;
      try {
        ws = new WebSocket(wsUrl);
        ws.binaryType = "arraybuffer";
      } catch (err) {
        closed = true;
        errored = true;
        if (callbacks && typeof callbacks.onError === "function") {
          callbacks.onError(err ? String(err.message || err) : "WebSocket constructor failed");
        }
        return { url: wsUrl, send() {}, close() {} };
      }

      ws.onopen = () => {
        if (closed) return;
        const queued = sendQueue;
        sendQueue = [];
        for (const chunk of queued) {
          try { ws.send(chunk); } catch {}
        }
        if (callbacks && typeof callbacks.onConnect === "function") {
          callbacks.onConnect();
        }
      };

      ws.onmessage = (ev) => {
        if (closed) return;
        const deliver = (bytes) => {
          if (closed) return;
          if (callbacks && typeof callbacks.onData === "function") {
            callbacks.onData(bytes);
          }
        };
        if (ev.data instanceof ArrayBuffer) {
          deliver(new Uint8Array(ev.data));
        } else if (typeof ev.data === "string") {
          deliver(textEnc.encode(ev.data));
        } else if (typeof Blob !== "undefined" && ev.data instanceof Blob) {
          ev.data.arrayBuffer().then((ab) => deliver(new Uint8Array(ab))).catch(() => {});
        }
      };

      ws.onerror = () => {
        if (closed || errored) return;
        errored = true;
        if (callbacks && typeof callbacks.onError === "function") {
          callbacks.onError("WebSocket error");
        }
      };

      ws.onclose = () => {
        if (closed) return;
        closed = true;
        sendQueue = [];
        if (callbacks && typeof callbacks.onClose === "function") {
          callbacks.onClose();
        }
      };

      return {
        url: wsUrl,
        send(bytes) {
          if (closed) return;
          const payload = bytes instanceof Uint8Array ? bytes : new Uint8Array(0);
          if (ws.readyState === WebSocket.OPEN) {
            try { ws.send(payload); } catch {}
          } else if (ws.readyState === WebSocket.CONNECTING) {
            sendQueue.push(payload);
          }
        },
        close() {
          if (closed) return;
          closed = true;
          sendQueue = [];
          try {
            ws.onopen = null;
            ws.onmessage = null;
            ws.onerror = null;
            ws.onclose = null;
            if (ws.readyState === WebSocket.OPEN || ws.readyState === WebSocket.CONNECTING) {
              ws.close();
            }
          } catch {}
        },
      };
    },
  };
}

export class BrowserCfioEngine {
  constructor(logFn, targetEl, options = {}) {
    this.log = logFn || (() => {});
    this.targetEl = targetEl || null;
    this.pendingIoResps = [];
    this.sockets = new Map();
    this.httpAborts = new Set();
    this.extCallbacks = new Set();
    this.sessionGen = 0;
    this.inFlightHttp = 0;
    this.totalHandled = 0;
    this.socketProxy = parseSocketProxySpec(options && options.socketProxy);
    this.socketTransport = (options && options.socketTransport)
      ? options.socketTransport
      : createWebSocketTransport(() => this.socketProxy);
  }

  setSocketProxy(spec) {
    this.socketProxy = parseSocketProxySpec(spec);
    return this.socketProxy;
  }

  setSocketTransport(transport) {
    this.socketTransport = transport || createWebSocketTransport(() => this.socketProxy);
  }

  _teardownSocketEntry(entry) {
    if (!entry) return;
    entry.closed = true;
    entry.connected = false;
    entry.sendQueue = [];
    entry.xmlRxBuf = new Uint8Array(0);
    if (entry.handle && typeof entry.handle.close === "function") {
      try { entry.handle.close(); } catch {}
    }
    entry.handle = null;
  }

  _flushXmlSocketData(entry, chunk) {
    if (!chunk || chunk.byteLength === 0) return;
    const prev = entry.xmlRxBuf;
    let combined;
    if (prev && prev.byteLength > 0) {
      combined = new Uint8Array(prev.byteLength + chunk.byteLength);
      combined.set(prev, 0);
      combined.set(chunk, prev.byteLength);
    } else {
      combined = chunk;
    }
    let start = 0;
    for (let i = 0; i < combined.byteLength; i++) {
      if (combined[i] === 0) {
        const msg = combined.slice(start, i);
        this.pendingIoResps.push({
          kind: IO_RESP_SOCK_EVENT,
          reqId: entry.reqId,
          isXml: 1,
          ownerObjId: entry.ownerObjId,
          evKind: IO_SOCK_EV_DATA,
          payload: msg,
        });
        start = i + 1;
      }
    }
    entry.xmlRxBuf = start < combined.byteLength ? combined.slice(start) : new Uint8Array(0);
  }

  get inFlightCount() {
    return this.inFlightHttp + this.sockets.size;
  }

  reset() {
    this.sessionGen++;
    this.pendingIoResps = [];
    this.inFlightHttp = 0;
    this.totalHandled = 0;
    for (const ac of this.httpAborts) {
      try { ac.abort(); } catch {}
    }
    this.httpAborts.clear();
    for (const entry of this.sockets.values()) {
      this._teardownSocketEntry(entry);
    }
    this.sockets.clear();
    for (const cbName of this.extCallbacks) {
      if (this.targetEl) {
        try { delete this.targetEl[cbName]; } catch {}
      }
    }
    this.extCallbacks.clear();
  }

  queueHostEnvInit(envObj) {
    this.pendingIoResps.push({
      kind: IO_RESP_EXT_RESULT,
      reqId: 0xFFFFFFFF,
      ok: 1,
      resultStr: JSON.stringify(envObj || {}),
    });
  }

  invokeExtCallback(fnName, argsArray) {
    if (!fnName) return false;
    const jsonArgs = JSON.stringify(Array.isArray(argsArray) ? argsArray : []);
    this.pendingIoResps.push({
      kind: IO_RESP_EXT_RESULT,
      reqId: 0xFFFFFFFE,
      ok: 1,
      resultStr: `${fnName}\n${jsonArgs}`,
    });
    return true;
  }

  registerExtCallback(fnName) {
    if (!fnName) return;
    this.extCallbacks.add(fnName);
    const self = this;
    const wrapper = function () {
      const args = Array.prototype.slice.call(arguments);
      return self.invokeExtCallback(fnName, args);
    };
    if (this.targetEl) {
      this.targetEl[fnName] = wrapper;
    }
  }

  drainEncodedResponses() {
    if (this.pendingIoResps.length === 0) return new Uint8Array(0);
    const HEAVY_THRESHOLD = 8192;
    const MAX_HEAVY_PER_FRAME = 2;
    const MAX_HEAVY_BYTES = 384 * 1024;
    const deliver = [];
    const deferred = [];
    let heavyCount = 0;
    let heavyBytes = 0;
    let heavyFull = false;
    for (let i = 0; i < this.pendingIoResps.length; i++) {
      const r = this.pendingIoResps[i];
      const isHeavyHttp =
        r &&
        r.kind === IO_RESP_HTTP &&
        r.body &&
        r.body.length > HEAVY_THRESHOLD;
      if (!isHeavyHttp) {
        deliver.push(r);
      } else if (!heavyFull) {
        const blen = r.body.length;
        if (
          heavyCount === 0 ||
          (heavyCount < MAX_HEAVY_PER_FRAME && heavyBytes + blen <= MAX_HEAVY_BYTES)
        ) {
          deliver.push(r);
          heavyCount++;
          heavyBytes += blen;
          if (heavyCount >= MAX_HEAVY_PER_FRAME || heavyBytes >= MAX_HEAVY_BYTES) {
            heavyFull = true;
          }
        } else {
          heavyFull = true;
          deferred.push(r);
        }
      } else {
        deferred.push(r);
      }
    }
    this.pendingIoResps = deferred;
    if (deliver.length === 0) return new Uint8Array(0);
    return encodeCfioResponses(deliver);
  }

  handleRequestBytes(ioOutBytes) {
    const reqs = decodeCfioRequests(ioOutBytes);
    for (const req of reqs) {
      this.totalHandled++;
      if (req.kind === IO_REQ_HTTP) {
        this.handleHttp(req);
      } else if (req.kind === IO_REQ_SOCK_CONNECT) {
        this.handleSockConnect(req);
      } else if (req.kind === IO_REQ_SOCK_SEND) {
        this.handleSockSend(req);
      } else if (req.kind === IO_REQ_SOCK_CLOSE) {
        this.handleSockClose(req);
      } else if (req.kind === IO_REQ_LSO_LOAD) {
        this.handleLsoLoad(req);
      } else if (req.kind === IO_REQ_LSO_SAVE) {
        this.handleLsoSave(req);
      } else if (req.kind === IO_REQ_EXT_CALL) {
        this.handleExtCall(req);
      } else if (req.kind === IO_REQ_NAV_URL) {
        this.log(`[CFIO navigateToURL] ${req.url} (window=${req.window || "_self"})`);
      }
    }
  }

  handleHttp(req) {
    const gen = this.sessionGen;
    const url = (req.url || "").trim();
    const isAllowedUrl =
      url.length > 0 &&
      (/^(https?:\/\/)/i.test(url) || !/^[a-zA-Z][a-zA-Z0-9+.-]*:/.test(url));

    if (!isAllowedUrl) {
      this.pendingIoResps.push({
        kind: IO_RESP_HTTP,
        reqId: req.reqId,
        ownerKind: req.ownerKind,
        ownerObjId: req.ownerObjId,
        statusCode: 0,
        ok: 0,
        finalUrl: url,
        body: new Uint8Array(0),
      });
      return;
    }

    const method = req.method === IO_HTTP_POST ? "POST" : "GET";
    const headers = {};
    if (req.contentType && req.contentType.length > 0) {
      headers["Content-Type"] = req.contentType;
    }
    const ac = typeof AbortController !== "undefined" ? new AbortController() : null;
    if (ac) this.httpAborts.add(ac);

    const init = { method, headers };
    if (ac) init.signal = ac.signal;
    if (method === "POST" && req.body && req.body.byteLength > 0) {
      init.body = req.body;
    }

    this.inFlightHttp++;
    Promise.resolve()
      .then(() => fetch(url, init))
      .then(async (res) => {
        const ab = await res.arrayBuffer();
        if (gen !== this.sessionGen) return;
        this.pendingIoResps.push({
          kind: IO_RESP_HTTP,
          reqId: req.reqId,
          ownerKind: req.ownerKind,
          ownerObjId: req.ownerObjId,
          statusCode: res.status & 0xFFFF,
          ok: res.ok ? 1 : 0,
          finalUrl: res.url || url,
          body: new Uint8Array(ab),
        });
      })
      .catch(() => {
        if (gen !== this.sessionGen) return;
        this.pendingIoResps.push({
          kind: IO_RESP_HTTP,
          reqId: req.reqId,
          ownerKind: req.ownerKind,
          ownerObjId: req.ownerObjId,
          statusCode: 0,
          ok: 0,
          finalUrl: url,
          body: new Uint8Array(0),
        });
      })
      .finally(() => {
        if (ac) this.httpAborts.delete(ac);
        if (gen === this.sessionGen) {
          this.inFlightHttp = Math.max(0, this.inFlightHttp - 1);
        }
      });
  }

  handleSockConnect(req) {
    const gen = this.sessionGen;
    this.handleSockClose(req);

    const host = (req.host || "").trim();
    const port = (req.port || 0) & 0xFFFF;
    const isXml = req.isXml ? 1 : 0;
    const entry = {
      handle: null,
      reqId: req.reqId,
      isXml,
      ownerObjId: req.ownerObjId,
      host,
      port,
      connected: false,
      closed: false,
      errored: false,
      sendQueue: [],
      xmlRxBuf: new Uint8Array(0),
    };
    this.sockets.set(req.ownerObjId, entry);

    const isCurrent = () =>
      gen === this.sessionGen && !entry.closed && this.sockets.get(entry.ownerObjId) === entry;

    const flushQueuedSends = () => {
      if (!entry.handle || typeof entry.handle.send !== "function" || entry.sendQueue.length === 0) return;
      const queued = entry.sendQueue;
      entry.sendQueue = [];
      for (const chunk of queued) {
        try { entry.handle.send(chunk); } catch {}
      }
    };

    const callbacks = {
      onConnect: () => {
        if (!isCurrent() || entry.connected) return;
        entry.connected = true;
        flushQueuedSends();
        this.pendingIoResps.push({
          kind: IO_RESP_SOCK_EVENT,
          reqId: entry.reqId,
          isXml: entry.isXml,
          ownerObjId: entry.ownerObjId,
          evKind: IO_SOCK_EV_CONNECT,
          payload: new Uint8Array(0),
        });
      },
      onData: (bytes) => {
        if (!isCurrent()) return;
        let payload;
        if (bytes instanceof Uint8Array) {
          payload = bytes;
        } else if (bytes instanceof ArrayBuffer) {
          payload = new Uint8Array(bytes);
        } else if (typeof bytes === "string") {
          payload = textEnc.encode(bytes);
        } else {
          return;
        }
        if (entry.isXml) {
          this._flushXmlSocketData(entry, payload);
        } else {
          this.pendingIoResps.push({
            kind: IO_RESP_SOCK_EVENT,
            reqId: entry.reqId,
            isXml: 0,
            ownerObjId: entry.ownerObjId,
            evKind: IO_SOCK_EV_DATA,
            payload,
          });
        }
      },
      onError: (reason) => {
        if (!isCurrent() || entry.errored) return;
        entry.errored = true;
        if (reason) this.log(`[CFIO Socket error ${host}:${port}] ${reason}`);
        this.pendingIoResps.push({
          kind: IO_RESP_SOCK_EVENT,
          reqId: entry.reqId,
          isXml: entry.isXml,
          ownerObjId: entry.ownerObjId,
          evKind: IO_SOCK_EV_ERROR,
          payload: new Uint8Array(0),
        });
      },
      onClose: () => {
        if (!isCurrent()) return;
        entry.closed = true;
        entry.connected = false;
        entry.sendQueue = [];
        entry.xmlRxBuf = new Uint8Array(0);
        this.sockets.delete(entry.ownerObjId);
        this.pendingIoResps.push({
          kind: IO_RESP_SOCK_EVENT,
          reqId: entry.reqId,
          isXml: entry.isXml,
          ownerObjId: entry.ownerObjId,
          evKind: IO_SOCK_EV_CLOSE,
          payload: new Uint8Array(0),
        });
      },
    };

    try {
      const transport = this.socketTransport || createWebSocketTransport(() => this.socketProxy);
      const handle = transport.connect(
        {
          reqId: req.reqId,
          ownerObjId: req.ownerObjId,
          host,
          port,
          isXml: Boolean(isXml),
          useTls: Boolean(req.useTls),
        },
        callbacks
      );
      entry.handle = handle || null;
      if (entry.closed) {
        if (entry.handle && typeof entry.handle.close === "function") {
          try { entry.handle.close(); } catch {}
        }
        entry.handle = null;
      } else if (entry.connected) {
        flushQueuedSends();
      }
    } catch (err) {
      if (isCurrent()) {
        entry.closed = true;
        entry.errored = true;
        this.sockets.delete(entry.ownerObjId);
        this.log(`[CFIO Socket connect failed ${host}:${port}] ${err ? (err.message || err) : "error"}`);
        this.pendingIoResps.push({
          kind: IO_RESP_SOCK_EVENT,
          reqId: req.reqId,
          isXml: entry.isXml,
          ownerObjId: req.ownerObjId,
          evKind: IO_SOCK_EV_ERROR,
          payload: new Uint8Array(0),
        });
      }
    }
  }

  handleSockSend(req) {
    const entry = this.sockets.get(req.ownerObjId);
    if (!entry || entry.closed) return;
    const data = req.payload instanceof Uint8Array ? req.payload : new Uint8Array(0);
    if (data.byteLength === 0) return;
    if (entry.connected && entry.handle && typeof entry.handle.send === "function") {
      try { entry.handle.send(data); } catch {}
    } else {
      entry.sendQueue.push(data);
    }
  }

  handleSockClose(req) {
    const entry = this.sockets.get(req.ownerObjId);
    if (!entry) return;
    this.sockets.delete(req.ownerObjId);
    this._teardownSocketEntry(entry);
  }

  handleLsoLoad(req) {
    const key = `cleverflash_lso_${req.name || "default"}`;
    let found = 0;
    let solBytes = new Uint8Array(0);
    try {
      const raw = window.localStorage.getItem(key);
      if (raw && raw.length > 0) {
        solBytes = base64ToBytes(raw);
        if (solBytes.byteLength > 0) found = 1;
      }
    } catch {
      found = 0;
      solBytes = new Uint8Array(0);
    }
    this.pendingIoResps.push({
      kind: IO_RESP_LSO_DATA,
      reqId: req.reqId,
      ownerObjId: req.ownerObjId,
      found,
      solBytes,
    });
  }

  handleLsoSave(req) {
    const key = `cleverflash_lso_${req.name || "default"}`;
    try {
      const b64 = bytesToBase64(req.solBytes);
      window.localStorage.setItem(key, b64);
    } catch {
      // Storage quota or private mode blocked cleanly
    }
  }

  handleExtCall(req) {
    const fnName = req.fnName || "";
    if (req.reqId === 0xFFFFFFFE && fnName === "__cfRegisterCallback") {
      this.registerExtCallback(req.argsJson || "");
      return;
    }
    let args = [];
    if (req.argsJson && req.argsJson.length > 0) {
      try {
        const parsed = JSON.parse(req.argsJson);
        args = Array.isArray(parsed) ? parsed : [parsed];
      } catch {
        args = [];
      }
    }

    const resolved = resolveExternalCallable(fnName);
    if (resolved) {
      try {
        const res = resolved.fn.apply(resolved.thisArg, args);
        let resultStr = "";
        if (res !== undefined && res !== null) {
          resultStr = typeof res === "string" ? res : JSON.stringify(res);
        }
        this.pendingIoResps.push({
          kind: IO_RESP_EXT_RESULT,
          reqId: req.reqId,
          ok: 1,
          resultStr: resultStr || "",
        });
      } catch (err) {
        this.log(`[CFIO ExternalInterface] ${fnName} threw: ${err && err.message ? err.message : err}`);
        this.pendingIoResps.push({
          kind: IO_RESP_EXT_RESULT,
          reqId: req.reqId,
          ok: 0,
          resultStr: "",
        });
      }
    } else {
      this.log(`[CFIO ExternalInterface] window.${fnName}(${req.argsJson || ""}) not defined`);
      this.pendingIoResps.push({
        kind: IO_RESP_EXT_RESULT,
        reqId: req.reqId,
        ok: 0,
        resultStr: "",
      });
    }
  }
}

// ---- 121-Byte FrameTelemetry Decoder ---------------------------------------

export function decodeTel(buf) {
  const dv = new DataView(buf.buffer, buf.byteOffset, buf.byteLength);
  let p = 0;
  const u8 = () => dv.getUint8(p++);
  const u32 = () => { const v = dv.getUint32(p, true); p += 4; return v; };
  const f32 = () => { const v = dv.getFloat32(p, true); p += 4; return v; };
  const u64 = () => { const lo = u32(), hi = u32(); return lo + hi * 4294967296; };
  const base = {
    swfVersion: u8(), isAvm2: u8() !== 0, playing: u8() !== 0, compression: u8(),
    curFrame: u32(), totalFrames: u32(), stageW: f32(), stageH: f32(), frameRate: f32(),
    activeNodes: u32(), drawCalls: u32(), visibleTris: u32(), visibleCurves: u32(),
    cachedShapes: u32(), cachedTextures: u32(), lruUsed: u64(), lruPeak: u64(),
    lruEvictions: u32(), swfShapes: u32(), swfBitmaps: u32(), swfSprites: u32(),
    avm1Tags: u32(), avm2Abcs: u32(), stateBytes: u32(),
    vmMode: 0, vmTraceCount: 0, vmOpsExecuted: 0,
    audioActiveChannels: 0, filterPassCount: 0, stage3dDrawCalls: 0,
    childSwfCount: 0, pendingIoCount: 0,
  };
  if (p + 9 <= buf.byteLength) {
    base.vmMode = u8();
    base.vmTraceCount = u32();
    base.vmOpsExecuted = u32();
  }
  if (p + 12 <= buf.byteLength) {
    base.audioActiveChannels = u32();
    base.filterPassCount = u32();
    base.stage3dDrawCalls = u32();
  }
  if (p + 8 <= buf.byteLength) {
    base.childSwfCount = u32();
    base.pendingIoCount = u32();
  }
  return base;
}

// ---- Web Audio API 44100 Hz Stereo I16 PCM Streaming Engine ----------------
// Primary path: Blob-URL AudioWorkletNode backed by a 16384-frame stereo Float32
// ring buffer (~67 ms prefill, linear resampling when ctx.sampleRate !== 44100,
// soft exponential fade-out on true underrun, zero-click reset).
// Graceful fallback (when audioWorklet is unavailable or fails to load):
// AudioBufferSourceNode with 0.08 s lead, snapping ONLY when nextTime < now.

const CF_AUDIO_WORKLET_CODE = `
class CfPcmRingProcessor extends AudioWorkletProcessor {
  constructor() {
    super();
    this.cap = 16384;
    this.mask = 16383;
    this.ringL = new Float32Array(this.cap);
    this.ringR = new Float32Array(this.cap);
    this.readIdx = 0;
    this.writeIdx = 0;
    this.buffered = 0;
    this.frac = 0.0;
    this.step = 44100.0 / sampleRate;
    this.exactRate = Math.abs(this.step - 1.0) < 1e-6;
    this.prefillFrames = 2940; // ~66.7 ms @ 44100 Hz (within 60-80 ms target)
    this.idleFlushQuanta = Math.max(4, Math.ceil((0.06 * sampleRate) / 128));
    this.fadeDecay = Math.exp(-1.0 / (0.0025 * sampleRate));
    this.fadeInSamples = Math.max(16, Math.round(0.0015 * sampleRate));
    this.started = false;
    this.idleQuanta = 0;
    this.lastL = 0.0;
    this.lastR = 0.0;
    this.fadeInPos = this.fadeInSamples;
    this.fadeStartL = 0.0;
    this.fadeStartR = 0.0;

    this.port.onmessage = (e) => {
      const msg = e.data;
      if (!msg) return;
      if (msg.type === "reset") {
        this.readIdx = 0;
        this.writeIdx = 0;
        this.buffered = 0;
        this.frac = 0.0;
        this.started = false;
        this.idleQuanta = 0;
        this.fadeInPos = this.fadeInSamples;
        return;
      }
      if (msg.type === "push") {
        const left = msg.left;
        const right = msg.right;
        if (!left || !right) return;
        const n = left.length;
        if (n <= 0) return;
        this.idleQuanta = 0;

        const cap = this.cap;
        const mask = this.mask;
        if (n >= cap) {
          const start = n - cap;
          this.ringL.set(left.subarray(start, n), 0);
          this.ringR.set(right.subarray(start, n), 0);
          this.readIdx = 0;
          this.writeIdx = 0;
          this.buffered = cap;
          this.frac = 0.0;
          return;
        }
        const excess = this.buffered + n - cap;
        if (excess > 0) {
          this.readIdx = (this.readIdx + excess) & mask;
          this.buffered -= excess;
        }
        const first = Math.min(n, cap - this.writeIdx);
        this.ringL.set(left.subarray(0, first), this.writeIdx);
        this.ringR.set(right.subarray(0, first), this.writeIdx);
        if (first < n) {
          this.ringL.set(left.subarray(first, n), 0);
          this.ringR.set(right.subarray(first, n), 0);
        }
        this.writeIdx = (this.writeIdx + n) & mask;
        this.buffered += n;
      }
    };
  }

  process(_inputs, outputs) {
    const out = outputs[0];
    if (!out || out.length === 0) return true;
    const outL = out[0];
    const outR = out.length > 1 ? out[1] : null;
    const len = outL.length;
    const minNeed = this.exactRate ? 1 : 2;
    const decay = this.fadeDecay;

    if (!this.started) {
      if (this.buffered >= this.prefillFrames) {
        this.started = true;
        this.idleQuanta = 0;
        this.fadeInPos = 0;
        this.fadeStartL = this.lastL;
        this.fadeStartR = this.lastR;
      } else if (this.buffered >= minNeed) {
        this.idleQuanta++;
        if (this.idleQuanta >= this.idleFlushQuanta) {
          this.started = true;
          this.idleQuanta = 0;
          this.fadeInPos = 0;
          this.fadeStartL = this.lastL;
          this.fadeStartR = this.lastR;
        }
      }
    }

    if (!this.started) {
      let l = this.lastL;
      let r = this.lastR;
      if (Math.abs(l) > 1e-6 || Math.abs(r) > 1e-6) {
        for (let i = 0; i < len; i++) {
          l *= decay;
          r *= decay;
          outL[i] = outR ? l : (l + r) * 0.5;
          if (outR) outR[i] = r;
        }
        this.lastL = Math.abs(l) > 1e-6 ? l : 0.0;
        this.lastR = Math.abs(r) > 1e-6 ? r : 0.0;
      } else {
        outL.fill(0.0);
        if (outR) outR.fill(0.0);
        this.lastL = 0.0;
        this.lastR = 0.0;
      }
      return true;
    }

    const ringL = this.ringL;
    const ringR = this.ringR;
    const mask = this.mask;
    const exactRate = this.exactRate;
    const step = this.step;
    const fadeInSamples = this.fadeInSamples;
    const invFadeIn = 1.0 / fadeInSamples;

    for (let i = 0; i < len; i++) {
      if (this.started && this.buffered >= minNeed) {
        let l, r;
        if (exactRate) {
          const idx = this.readIdx;
          l = ringL[idx];
          r = ringR[idx];
          this.readIdx = (idx + 1) & mask;
          this.buffered--;
        } else {
          const i0 = this.readIdx;
          const i1 = (i0 + 1) & mask;
          const f = this.frac;
          l = ringL[i0] + (ringL[i1] - ringL[i0]) * f;
          r = ringR[i0] + (ringR[i1] - ringR[i0]) * f;
          const nextFrac = f + step;
          const adv = nextFrac | 0;
          this.frac = nextFrac - adv;
          if (adv > 0) {
            const take = adv < this.buffered ? adv : this.buffered;
            this.readIdx = (i0 + take) & mask;
            this.buffered -= take;
          }
        }
        if (this.fadeInPos < fadeInSamples) {
          const g = (this.fadeInPos + 1) * invFadeIn;
          l = this.fadeStartL * (1.0 - g) + l * g;
          r = this.fadeStartR * (1.0 - g) + r * g;
          this.fadeInPos++;
        }
        this.lastL = l;
        this.lastR = r;
        outL[i] = outR ? l : (l + r) * 0.5;
        if (outR) outR[i] = r;
      } else {
        if (this.started) {
          this.started = false;
          this.idleQuanta = 0;
          if (this.buffered < minNeed) {
            this.readIdx = this.writeIdx;
            this.buffered = 0;
            this.frac = 0.0;
          }
        }
        this.lastL *= decay;
        this.lastR *= decay;
        if (Math.abs(this.lastL) < 1e-6) this.lastL = 0.0;
        if (Math.abs(this.lastR) < 1e-6) this.lastR = 0.0;
        outL[i] = outR ? this.lastL : (this.lastL + this.lastR) * 0.5;
        if (outR) outR[i] = this.lastR;
      }
    }
    return true;
  }
}
registerProcessor("cf-pcm-ring-processor", CfPcmRingProcessor);
`;

class WebAudioPcmPlayer {
  constructor() {
    this.ctx = null;
    this.gain = null;
    this.muted = false;
    this.nextTime = 0;
    this.workletState = "idle"; // "idle" | "loading" | "ready" | "failed"
    this.workletNode = null;
    this.pendingWorkletChunks = [];
    this.fallbackSources = new Set();
  }

  initWorklet() {
    if (!this.ctx || this.workletState !== "idle") return;
    if (
      !this.ctx.audioWorklet ||
      typeof AudioWorkletNode === "undefined" ||
      typeof Blob === "undefined" ||
      typeof URL === "undefined" ||
      typeof URL.createObjectURL !== "function"
    ) {
      this.workletState = "failed";
      return;
    }
    this.workletState = "loading";
    const ctx = this.ctx;
    let url = "";
    try {
      const blob = new Blob([CF_AUDIO_WORKLET_CODE], { type: "application/javascript" });
      url = URL.createObjectURL(blob);
      ctx.audioWorklet
        .addModule(url)
        .then(() => {
          try { URL.revokeObjectURL(url); } catch {}
          if (this.ctx !== ctx) return;
          const node = new AudioWorkletNode(ctx, "cf-pcm-ring-processor", {
            numberOfInputs: 0,
            numberOfOutputs: 1,
            outputChannelCount: [2],
          });
          node.connect(this.gain);
          this.workletNode = node;
          this.workletState = "ready";
          const queued = this.pendingWorkletChunks;
          this.pendingWorkletChunks = [];
          for (const chunk of queued) {
            node.port.postMessage(
              { type: "push", left: chunk.left, right: chunk.right },
              [chunk.left.buffer, chunk.right.buffer]
            );
          }
        })
        .catch(() => {
          try { if (url) URL.revokeObjectURL(url); } catch {}
          this.workletState = "failed";
          this.pendingWorkletChunks = [];
        });
    } catch {
      try { if (url) URL.revokeObjectURL(url); } catch {}
      this.workletState = "failed";
      this.pendingWorkletChunks = [];
    }
  }

  unlock() {
    if (this.muted) return;
    try {
      if (!this.ctx) {
        const AudioCtx = window.AudioContext || window.webkitAudioContext;
        if (!AudioCtx) return;
        try {
          this.ctx = new AudioCtx({ sampleRate: 44100 });
        } catch {
          this.ctx = new AudioCtx();
        }
        this.gain = this.ctx.createGain();
        this.gain.gain.value = this.muted ? 0.0 : 1.0;
        this.gain.connect(this.ctx.destination);
        this.initWorklet();
      } else if (this.workletState === "idle") {
        this.initWorklet();
      }
      if (this.ctx.state === "suspended") {
        this.ctx.resume().catch(() => {});
      }
    } catch {
      // Autoplay / WebAudio blocked cleanly — never crash host loop
    }
  }

  setMuted(m) {
    this.muted = !!m;
    if (this.gain && this.ctx) {
      this.gain.gain.setValueAtTime(this.muted ? 0.0 : 1.0, this.ctx.currentTime);
    }
    if (!this.muted) {
      this.reset();
      this.unlock();
    }
  }

  toggleMute() {
    this.setMuted(!this.muted);
    return this.muted;
  }

  reset() {
    this.nextTime = 0;
    this.pendingWorkletChunks = [];
    if (this.workletNode) {
      try { this.workletNode.port.postMessage({ type: "reset" }); } catch {}
    }
    if (this.fallbackSources.size > 0) {
      for (const src of this.fallbackSources) {
        try {
          src.onended = null;
          src.stop();
          src.disconnect();
        } catch {}
      }
      this.fallbackSources.clear();
    }
  }

  pushStereoI16(pcmBytes) {
    if (this.muted || !pcmBytes || pcmBytes.byteLength < 4) return;
    if (!this.ctx || this.ctx.state !== "running") return;
    const numFrames = pcmBytes.byteLength >>> 2;
    if (numFrames <= 0) return;

    if (this.workletState === "idle") {
      this.initWorklet();
    }

    const dv = new DataView(pcmBytes.buffer, pcmBytes.byteOffset, pcmBytes.byteLength);
    const inv = 1.0 / 32768.0;

    if (this.workletState === "ready" && this.workletNode) {
      try {
        const chL = new Float32Array(numFrames);
        const chR = new Float32Array(numFrames);
        for (let i = 0; i < numFrames; i++) {
          chL[i] = dv.getInt16(i * 4, true) * inv;
          chR[i] = dv.getInt16(i * 4 + 2, true) * inv;
        }
        this.workletNode.port.postMessage(
          { type: "push", left: chL, right: chR },
          [chL.buffer, chR.buffer]
        );
        return;
      } catch {
        this.workletState = "failed";
        try { this.workletNode.disconnect(); } catch {}
        this.workletNode = null;
      }
    }

    if (this.workletState === "loading") {
      const chL = new Float32Array(numFrames);
      const chR = new Float32Array(numFrames);
      for (let i = 0; i < numFrames; i++) {
        chL[i] = dv.getInt16(i * 4, true) * inv;
        chR[i] = dv.getInt16(i * 4 + 2, true) * inv;
      }
      if (this.pendingWorkletChunks.length >= 16) {
        this.pendingWorkletChunks.shift();
      }
      this.pendingWorkletChunks.push({ left: chL, right: chR });
      return;
    }

    // Graceful fallback: AudioBufferSourceNode with 0.08 s lead,
    // snapping ONLY when nextTime < now (never now + 0.005).
    try {
      const buf = this.ctx.createBuffer(2, numFrames, 44100);
      const chL = buf.getChannelData(0);
      const chR = buf.getChannelData(1);
      for (let i = 0; i < numFrames; i++) {
        chL[i] = dv.getInt16(i * 4, true) * inv;
        chR[i] = dv.getInt16(i * 4 + 2, true) * inv;
      }
      const now = this.ctx.currentTime;
      if (this.nextTime === 0 || this.nextTime < now || this.nextTime > now + 0.5) {
        this.nextTime = now + 0.08;
      }
      const src = this.ctx.createBufferSource();
      src.buffer = buf;
      src.connect(this.gain);
      this.fallbackSources.add(src);
      src.onended = () => {
        this.fallbackSources.delete(src);
        try { src.disconnect(); } catch {}
      };
      src.start(this.nextTime);
      this.nextTime += buf.duration;
    } catch {
      // Ignore transient Web Audio scheduling errors
    }
  }
}

const KEY_CODE_BITS = {
  ArrowLeft:    1 << 0,
  ArrowRight:   1 << 1,
  ArrowUp:      1 << 2,
  ArrowDown:    1 << 3,
  Space:        1 << 4,
  Enter:        1 << 5,
  ShiftLeft:    1 << 6,
  ShiftRight:   1 << 6,
  ControlLeft:  1 << 7,
  ControlRight: 1 << 7,
  KeyW:         1 << 8,
  KeyA:         1 << 9,
  KeyS:         1 << 10,
  KeyD:         1 << 11,
  KeyZ:         1 << 12,
  KeyX:         1 << 13,
  KeyC:         1 << 14,
  KeyV:         1 << 15,
  KeyT:         1 << 16,
  KeyP:         1 << 17,
  Escape:       1 << 18,
  KeyQ:         1 << 19,
  KeyE:         1 << 20,
  KeyI:         1 << 21,
  KeyJ:         1 << 22,
  KeyK:         1 << 23,
  KeyL:         1 << 24,
};

const MODIFIER_ONLY_KEYS = new Set(["Shift", "Control", "Alt", "Meta", "CapsLock"]);

const PREVIEW_MODES = [
  { flags: 0, label: "Preview Symbols: Off" },
  { flags: 1, label: "Preview Symbols: On" },
  { flags: 3, label: "Preview Symbols: Auto-Fit" },
];

const CF_FLAG_DIAG_WARN = 0x04;
const CF_FLAG_DIAG_VERBOSE = 0x08;
const MAX_TRACE_LINES = 200;

function classifyTraceLine(line) {
  if (line.startsWith("[CF:ERR:")) return "cf-log-err";
  if (line.startsWith("[CF:WARN:")) return "cf-log-warn";
  if (line.startsWith("[CF:INFO:")) return "cf-log-info";
  return "";
}

const JIT_DEMO_SPECS = [
  { demoId: 0, label: "fibLoop(30)", args: [30] },
  { demoId: 1, label: "fibBitwiseStress(50)", args: [50] },
  { demoId: 2, label: "switchBitwiseEval(2, 17, 5)", args: [2, 17, 5] },
];

function vmModeLabel(m) {
  return m === 2 ? "AVM2" : (m === 1 ? "AVM1" : "None");
}

function demoLabel(sceneId) {
  if (sceneId === 4) return "Showcase #4 (Filters+Audio+Stage3D)";
  if (sceneId === 5) return "Showcase #5 (Phase 6 Full)";
  return `Showcase #${sceneId}`;
}

async function boot() {
  const canvas = document.getElementById("stage");
  const statusEl = document.getElementById("status");
  const statsEl = document.getElementById("stats");
  const traceEl = document.getElementById("trace-log");
  const jitLogEl = document.getElementById("jit-log");
  const jitBadgeEl = document.getElementById("jit-badge");
  const badgeFiltersEl = document.getElementById("badge-filters");
  const badgeS3dEl = document.getElementById("badge-s3d");
  const badgeAudioEl = document.getElementById("badge-audio");
  const badgeChildSwfsEl = document.getElementById("badge-child-swfs");
  const badgeHostIoEl = document.getElementById("badge-host-io");
  const badgeVerEl = document.getElementById("badge-ver");
  const btnMute = document.getElementById("btn-mute");
  const btnPreviewSym = document.getElementById("btn-preview-sym");
  const chkDiagWarn = document.getElementById("chk-diag-warn");
  const chkDiagVerbose = document.getElementById("chk-diag-verbose");

  const renderer = new WebGL2FlashRenderer(canvas);
  const audio = new WebAudioPcmPlayer();
  let hasTraceEntries = false;

  function clearTraces() {
    hasTraceEntries = false;
    if (traceEl) traceEl.textContent = "(no trace output yet)";
  }

  function appendTraceText(txt) {
    if (!txt) return;
    const parts = txt.split(/\r?\n/);
    let appended = false;
    for (const ln of parts) {
      if (ln.length === 0) continue;
      const cls = classifyTraceLine(ln);
      if (cls === "cf-log-err") {
        console.error(ln);
      } else if (cls === "cf-log-warn") {
        console.warn(ln);
      } else if (cls === "cf-log-info") {
        console.debug(ln);
      } else {
        console.log("[trace]", ln);
      }
      if (traceEl) {
        if (!hasTraceEntries) {
          traceEl.textContent = "";
          hasTraceEntries = true;
        }
        const span = document.createElement("span");
        if (cls) span.className = cls;
        span.textContent = `${ln}\n`;
        traceEl.appendChild(span);
        while (traceEl.childElementCount > MAX_TRACE_LINES) {
          traceEl.removeChild(traceEl.firstChild);
        }
        appended = true;
      }
    }
    if (appended && traceEl) {
      traceEl.scrollTop = traceEl.scrollHeight;
    }
  }

  const bootCfg = (typeof window !== "undefined" && window.CLEVER_FLASH_CONFIG) ? window.CLEVER_FLASH_CONFIG : {};
  const bootParams = (typeof window !== "undefined" && window.location && window.location.search)
    ? new URLSearchParams(window.location.search)
    : new URLSearchParams();
  const queryProxySpec = bootParams.get("socketProxy") || "";
  const initialProxySpec = queryProxySpec || bootCfg.socketProxy || "";
  const ioEngine = new BrowserCfioEngine(appendTraceText, canvas, {
    socketProxy: initialProxySpec,
    socketTransport: bootCfg.socketTransport || null,
  });

  const inputSocketProxy = document.getElementById("input-socket-proxy");
  const btnApplyProxy = document.getElementById("btn-apply-proxy");
  const badgeProxyStatus = document.getElementById("badge-proxy-status");
  function refreshProxyHud() {
    if (!badgeProxyStatus) return;
    const n = ioEngine.socketProxy.length;
    badgeProxyStatus.textContent = n > 0 ? `Proxy: ${n} rule${n === 1 ? "" : "s"}` : "Proxy: Direct WS";
    badgeProxyStatus.classList.toggle("pill-ok", n > 0);
  }
  if (inputSocketProxy) {
    if (typeof initialProxySpec === "string") {
      inputSocketProxy.value = initialProxySpec;
    } else if (ioEngine.socketProxy.length > 0) {
      inputSocketProxy.value = ioEngine.socketProxy
        .map((r) => `${r.host}${r.port ? `:${r.port}` : ""}=${r.proxyUrl}`)
        .join(", ");
    }
    const applyFromInput = () => {
      const rules = ioEngine.setSocketProxy(inputSocketProxy.value);
      refreshProxyHud();
      appendTraceText(`[CFIO] Socket proxy updated (${rules.length} rule${rules.length === 1 ? "" : "s"})`);
    };
    if (btnApplyProxy) btnApplyProxy.onclick = applyFromInput;
    inputSocketProxy.addEventListener("keydown", (e) => {
      if (e.key === "Enter") {
        e.preventDefault();
        applyFromInput();
        if (typeof canvas.focus === "function") canvas.focus();
      }
    });
  }
  refreshProxyHud();

  const resp = await fetch("../dist/clever_flash.wasm");
  if (!resp.ok) throw new Error(`Failed to load dist/clever_flash.wasm (${resp.status})`);
  const wasmBuf = await resp.arrayBuffer();
  const { instance } = await WebAssembly.instantiate(wasmBuf, {});
  const ex = instance.exports;

  const ver = ex.cfVersion() >>> 0;
  const verStr = `v${(ver >> 16) & 255}.${(ver >> 8) & 255}.${ver & 255}`;
  const isV4 = ver >= 0x00000400;
  const isV3 = ver >= 0x00000300;
  const hasSession =
    typeof ex.cfSessionCreate === "function" &&
    typeof ex.cfSessionStep === "function" &&
    typeof ex.cfSessionDestroy === "function";
  const hasStepEx = typeof ex.cfStepFrameEx === "function";
  const hasStepBank = typeof ex.cfStepFrameBank === "function" && typeof ex.cfMergeChildBank === "function";
  const hasInspectSymbols =
    typeof ex.cfSessionInspectSymbols === "function" || typeof ex.cfInspectSwfSymbols === "function";
  if (badgeVerEl) badgeVerEl.textContent = `Core ${verStr}`;

  // Reusable empty Bytes handle for zero-alloc idle `ioInBytes` / empty `childBankBytes`
  const emptyBytesH = allocBytes(ex, new Uint8Array(0));

  let sessionId = 0;
  let metaH = 0, bodyH = 0, stateH = 0, childBankH = 0;
  let pendingCtrl = 0;
  let mouseX = -1000, mouseY = -1000, mouseBtns = 0;
  let keysMask = 0;
  let keyEventQueue = [];
  let previewModeIdx = 0;
  let previewFlags = 0;
  let diagWarnEnabled = chkDiagWarn ? chkDiagWarn.checked : true;
  let diagVerboseEnabled = chkDiagVerbose ? chkDiagVerbose.checked : false;
  let currentLabel = "";
  let currentSymbols = [];

  function getEffectivePreviewFlags() {
    let f = previewFlags & 0x03;
    if (diagWarnEnabled) f |= CF_FLAG_DIAG_WARN;
    if (diagVerboseEnabled) f |= CF_FLAG_DIAG_VERBOSE;
    return f & 0xFF;
  }

  function inspectLoadedSymbols() {
    if (sessionId && typeof ex.cfSessionInspectSymbols === "function") {
      const sh = ex.cfSessionInspectSymbols(sessionId >>> 0);
      const sp = ex.clv_bytes_data(sh) >>> 0;
      const sl = Number(ex.clv_bytes_len(sh));
      const txt = sl > 0 ? textDec.decode(new Uint8Array(ex.memory.buffer, sp, sl)) : "";
      ex.clv_drop(sh);
      return txt.split("\n").filter((l) => l.length > 0);
    }
    if (!hasInspectSymbols || !metaH) return [];
    const mp = ex.clv_bytes_data(metaH) >>> 0;
    const ml = ex.clv_bytes_len(metaH);
    const sh = ex.cfInspectSwfSymbols(mp, ml);
    const sp = ex.clv_bytes_data(sh) >>> 0;
    const sl = Number(ex.clv_bytes_len(sh));
    const txt = sl > 0 ? textDec.decode(new Uint8Array(ex.memory.buffer, sp, sl)) : "";
    ex.clv_drop(sh);
    return txt.split("\n").filter((l) => l.length > 0);
  }

  function updatePreviewButtonUi() {
    if (!btnPreviewSym) return;
    const mode = PREVIEW_MODES[previewModeIdx] || PREVIEW_MODES[0];
    btnPreviewSym.textContent = mode.label;
    btnPreviewSym.classList.toggle("btn-active", mode.flags !== 0);
  }

  function setPreviewFlags(flags) {
    const modeBits = flags & 0x03;
    const idx = PREVIEW_MODES.findIndex((m) => m.flags === modeBits);
    previewModeIdx = idx >= 0 ? idx : 0;
    previewFlags = PREVIEW_MODES[previewModeIdx].flags;
    updatePreviewButtonUi();
    if (sessionId || (metaH && bodyH && stateH)) {
      pendingCtrl |= 8; // Re-initialize preview auto-fit cleanly on live SWF
    }
  }

  function setDiagFlags(warnEnabled, verboseEnabled) {
    diagWarnEnabled = !!warnEnabled;
    diagVerboseEnabled = !!verboseEnabled;
    if (chkDiagWarn) chkDiagWarn.checked = diagWarnEnabled;
    if (chkDiagVerbose) chkDiagVerbose.checked = diagVerboseEnabled;
  }

  function freeSession() {
    if (sessionId) { ex.cfSessionDestroy(sessionId >>> 0); sessionId = 0; }
    if (metaH) { ex.clv_drop(metaH); metaH = 0; }
    if (bodyH) { ex.clv_drop(bodyH); bodyH = 0; }
    if (stateH) { ex.clv_drop(stateH); stateH = 0; }
    if (childBankH) { ex.clv_drop(childBankH); childBankH = 0; }
    renderer.clearResources();
    audio.reset();
    ioEngine.reset();
    keyEventQueue = [];
    currentSymbols = [];
    clearTraces();
  }

  const welcomeEl = document.getElementById("stage-welcome");

  function loadSwfBytes(rawU8, label) {
    freeSession();
    const t0 = performance.now();
    const rawH = allocBytes(ex, rawU8);
    const rawPtr = ex.clv_bytes_data(rawH) >>> 0;
    let bodyCopy = null;

    if (hasSession) {
      const sid = ex.cfSessionCreate(rawPtr, BigInt(rawU8.byteLength)) >>> 0;
      ex.clv_drop(rawH);
      if (!sid) {
        let msg = "session creation failed";
        if (typeof ex.cfSessionLastError === "function") {
          const eh = ex.cfSessionLastError();
          const ep = ex.clv_bytes_data(eh) >>> 0;
          const el = Number(ex.clv_bytes_len(eh));
          if (el > 0) msg = textDec.decode(new Uint8Array(ex.memory.buffer, ep, el));
          ex.clv_drop(eh);
        }
        statusEl.textContent = `Load error (${label}): ${msg}`;
        return;
      }
      sessionId = sid;
      if (typeof ex.cfSessionGetBody === "function") {
        const bh = ex.cfSessionGetBody(sessionId >>> 0);
        const bp = ex.clv_bytes_data(bh) >>> 0;
        const bl = Number(ex.clv_bytes_len(bh));
        bodyCopy = new Uint8Array(new Uint8Array(ex.memory.buffer, bp, bl));
        ex.clv_drop(bh);
      }
    } else {
      const resH = ex.cfLoadSwf(rawPtr, BigInt(rawU8.byteLength));
      ex.clv_drop(rawH);

      const resPtr = ex.clv_bytes_data(resH) >>> 0;
      const resLen = Number(ex.clv_bytes_len(resH));
      const view = new Uint8Array(ex.memory.buffer, resPtr, resLen);
      const dv = new DataView(ex.memory.buffer, resPtr, resLen);
      const magic = dv.getUint32(0, true);
      if (magic === 0x52524543) {
        const elen = dv.getUint32(4, true);
        const msg = textDec.decode(view.subarray(8, 8 + elen));
        ex.clv_drop(resH);
        statusEl.textContent = `Load error (${label}): ${msg}`;
        return;
      }
      const mlen = dv.getUint32(4, true);
      const blen = dv.getUint32(8, true);
      const slen = dv.getUint32(12, true);
      const metaCopy = new Uint8Array(view.subarray(16, 16 + mlen));
      bodyCopy = new Uint8Array(view.subarray(16 + mlen, 16 + mlen + blen));
      const stateCopy = new Uint8Array(view.subarray(16 + mlen + blen, 16 + mlen + blen + slen));
      ex.clv_drop(resH);

      metaH = allocBytes(ex, metaCopy);
      bodyH = allocBytes(ex, bodyCopy);
      stateH = allocBytes(ex, stateCopy);
    }

    currentLabel = label;
    if (welcomeEl) welcomeEl.classList.add("hidden");
    currentSymbols = inspectLoadedSymbols();
    const pageParams = {};
    if (typeof window !== "undefined" && window.location && window.location.search) {
      const usp = new URLSearchParams(window.location.search);
      for (const [k, v] of usp.entries()) pageParams[k] = v;
    }
    const hostBootBase64 = bodyCopy ? tryPredecodeEmbeddedHostPayload(bodyCopy) : "";
    const swfUrl = (typeof window !== "undefined" && window.location)
      ? new URL(encodeURIComponent(label || "movie.swf"), window.location.href).href
      : "http://localhost/movie.swf";
    ioEngine.queueHostEnvInit({
      playerType: "PlugIn",
      sandboxType: "remote",
      url: swfUrl,
      hostCodecReady: Boolean(hostBootBase64) || Boolean(typeof window !== "undefined" && window.CleverFlashHostBridge && typeof window.CleverFlashHostBridge.isAvailable === "function" && window.CleverFlashHostBridge.isAvailable()),
      hostBootBase64,
      parameters: pageParams,
    });
    const dt = (performance.now() - t0).toFixed(2);
    const symSuffix = hasInspectSymbols ? ` · ${currentSymbols.length} symbols` : "";
    const modeTag = sessionId ? " · Session" : (hasStepBank ? " · Bank" : "");
    statusEl.textContent =
      `CleverFlash ${verStr} (${(wasmBuf.byteLength / 1024).toFixed(1)} KB WASM${modeTag}) · ` +
      `Loaded ${label} in ${dt} ms${symSuffix}`;
  }

  function loadDemo(sceneId) {
    audio.unlock();
    const h = ex.cfGenerateDemoSwf(sceneId);
    const p = ex.clv_bytes_data(h) >>> 0;
    const n = Number(ex.clv_bytes_len(h));
    const copy = new Uint8Array(new Uint8Array(ex.memory.buffer, p, n));
    ex.clv_drop(h);
    loadSwfBytes(copy, demoLabel(sceneId));
    if (canvas && typeof canvas.focus === "function") canvas.focus();
  }

  // ---- Live V8 ABC -> WASM 1.0 JIT Verification & Microbenchmark -----------

  async function runCleverFlashJit() {
    if (typeof ex.cfJitCompileDemo !== "function") {
      const msg = `ABC->WASM JIT exports unavailable in loaded WASM (${verStr}). Rebuild dist/clever_flash.wasm.`;
      if (jitLogEl) jitLogEl.textContent = msg;
      appendTraceText(`[JIT] ${msg}`);
      return { ok: false, error: msg };
    }

    const lines = [];
    const results = [];
    let allExact = true;
    const ITERATIONS = 50000;

    lines.push("Method                       | Valid | JIT === Interp Reference | WASM B | 50k Live V8 Bench");
    lines.push("-----------------------------+-------+--------------------------+--------+--------------------");

    for (const spec of JIT_DEMO_SPECS) {
      const tc0 = performance.now();
      const h = ex.cfJitCompileDemo(spec.demoId >>> 0);
      const compileMs = performance.now() - tc0;
      const ptr = ex.clv_bytes_data(h) >>> 0;
      const len = Number(ex.clv_bytes_len(h));
      const packet = new Uint8Array(new Uint8Array(ex.memory.buffer, ptr, len));
      ex.clv_drop(h);

      if (packet.byteLength < 8) {
        allExact = false;
        lines.push(`${spec.label.padEnd(28)} | ERR   | truncated CFJT packet    |      0 | -`);
        continue;
      }
      const dv = new DataView(packet.buffer, packet.byteOffset, packet.byteLength);
      const magic = dv.getUint32(0, true);
      if (magic === 0x52524543) {
        const elen = dv.getUint32(4, true);
        const errMsg = textDec.decode(packet.subarray(8, 8 + elen));
        allExact = false;
        lines.push(`${spec.label.padEnd(28)} | ERR   | ${errMsg}`);
        continue;
      }
      if (magic !== 0x544A4643 || packet.byteLength < 32) {
        allExact = false;
        lines.push(`${spec.label.padEnd(28)} | ERR   | invalid magic 0x${magic.toString(16)}`);
        continue;
      }

      const blockCount = dv.getUint32(4, true);
      const abcOpCount = dv.getUint32(8, true);
      const paramCount = dv.getUint32(12, true);
      const interpRef = dv.getFloat64(16, true);
      const wasmLen = dv.getUint32(24, true);
      const nameLen = dv.getUint32(28, true);
      const methodName = textDec.decode(packet.subarray(32, 32 + nameLen));
      const wasmBytes = packet.subarray(32 + nameLen, 32 + nameLen + wasmLen);

      const valid = WebAssembly.validate(wasmBytes);
      let jitResult = NaN;
      let exact = false;
      let benchMs = 0;

      if (valid) {
        const modRes = await WebAssembly.instantiate(wasmBytes, {});
        const runFn = modRes.instance.exports.run;
        if (spec.args.length === 1) {
          const a0 = spec.args[0];
          jitResult = runFn(a0);
          let sink = 0;
          for (let i = 0; i < 1000; i++) sink += runFn(a0);
          const tb0 = performance.now();
          for (let i = 0; i < ITERATIONS; i++) sink += runFn(a0);
          benchMs = performance.now() - tb0;
          globalThis.__cfJitSink = sink;
        } else if (spec.args.length === 3) {
          const [a0, a1, a2] = spec.args;
          jitResult = runFn(a0, a1, a2);
          let sink = 0;
          for (let i = 0; i < 1000; i++) sink += runFn(a0, a1, a2);
          const tb0 = performance.now();
          for (let i = 0; i < ITERATIONS; i++) sink += runFn(a0, a1, a2);
          benchMs = performance.now() - tb0;
          globalThis.__cfJitSink = sink;
        } else {
          jitResult = runFn(...spec.args);
          let sink = 0;
          const tb0 = performance.now();
          for (let i = 0; i < ITERATIONS; i++) sink += runFn(...spec.args);
          benchMs = performance.now() - tb0;
          globalThis.__cfJitSink = sink;
        }
        exact = Object.is(jitResult, interpRef) || jitResult === interpRef;
      }

      if (!valid || !exact) allExact = false;

      const nsPerCall = (benchMs * 1e6) / ITERATIONS;
      const eqStr = `${jitResult} ${exact ? "===" : "!=="} ${interpRef}`;
      const colName = `${methodName}(${spec.args.join(",")})`.padEnd(28);
      const colValid = (valid ? "PASS" : "FAIL").padEnd(5);
      const colEq = eqStr.padEnd(24);
      const colBytes = String(wasmLen).padStart(6);
      const colBench = `${benchMs.toFixed(2)} ms (${nsPerCall.toFixed(0)} ns/call)`;
      lines.push(`${colName} | ${colValid} | ${colEq} | ${colBytes} | ${colBench}`);

      results.push({
        demoId: spec.demoId,
        methodName,
        args: spec.args,
        blockCount,
        abcOpCount,
        paramCount,
        wasmLen,
        compileMs,
        valid,
        jitResult,
        interpRef,
        exact,
        benchMs,
        nsPerCall,
      });

      appendTraceText(
        `[JIT] ${methodName}(${spec.args.join(",")}): validate=${valid} jit=${jitResult} ref=${interpRef} ` +
        `exact=${exact} (${wasmLen}B WASM, ${blockCount} blks, ${abcOpCount} ops, 50k in ${benchMs.toFixed(2)}ms)`
      );
    }

    // Also scan the currently loaded SWF via `cfJitScanSwf(meta, body)`
    let swfScan = null;
    if (typeof ex.cfJitScanSwf === "function" &&
        ((sessionId && typeof ex.cfSessionGetMeta === "function" && typeof ex.cfSessionGetBody === "function") || (metaH && bodyH))) {
      const ts0 = performance.now();
      let scanMetaH = metaH, scanBodyH = bodyH, dropScanHandles = false;
      if (sessionId) {
        scanMetaH = ex.cfSessionGetMeta(sessionId >>> 0);
        scanBodyH = ex.cfSessionGetBody(sessionId >>> 0);
        dropScanHandles = true;
      }
      const mp = ex.clv_bytes_data(scanMetaH) >>> 0, ml = ex.clv_bytes_len(scanMetaH);
      const bp = ex.clv_bytes_data(scanBodyH) >>> 0, bl = ex.clv_bytes_len(scanBodyH);
      const sh = ex.cfJitScanSwf(mp, ml, bp, bl);
      if (dropScanHandles) {
        ex.clv_drop(scanMetaH);
        ex.clv_drop(scanBodyH);
      }
      const scanMs = performance.now() - ts0;
      const sp = ex.clv_bytes_data(sh) >>> 0;
      const sl = Number(ex.clv_bytes_len(sh));
      const spkt = new Uint8Array(new Uint8Array(ex.memory.buffer, sp, sl));
      ex.clv_drop(sh);

      if (spkt.byteLength >= 24) {
        const sdv = new DataView(spkt.buffer, spkt.byteOffset, spkt.byteLength);
        const smagic = sdv.getUint32(0, true);
        if (smagic === 0x534A4643) {
          const totalMethods = sdv.getUint32(4, true);
          const eligibleMethods = sdv.getUint32(8, true);
          const compiledOk = sdv.getUint32(12, true);
          const totalWasmBytes = sdv.getUint32(16, true);
          const sampleWasmLen = sdv.getUint32(20, true);
          const sampleBytes = sampleWasmLen > 0 ? spkt.subarray(24, 24 + sampleWasmLen) : null;
          const sampleValid = sampleBytes ? WebAssembly.validate(sampleBytes) : null;
          swfScan = {
            label: currentLabel,
            totalMethods,
            eligibleMethods,
            compiledOk,
            totalWasmBytes,
            sampleWasmLen,
            sampleValid,
            scanMs,
          };
          lines.push("");
          lines.push(
            `SWF Scan (${currentLabel}): ${compiledOk}/${eligibleMethods} eligible compiled ` +
            `(${totalMethods} total ABC methods, ${totalWasmBytes}B WASM in ${scanMs.toFixed(2)} ms` +
            `${sampleWasmLen > 0 ? `, sample ${sampleWasmLen}B V8 validate=${sampleValid}` : ""})`
          );
          appendTraceText(
            `[JIT CFJS] ${currentLabel}: ${compiledOk}/${eligibleMethods} compiled ` +
            `(${totalMethods} ABC methods, ${totalWasmBytes}B WASM, ${scanMs.toFixed(2)}ms)`
          );
        }
      }
    }

    if (jitLogEl) jitLogEl.textContent = lines.join("\n");
    if (jitBadgeEl) {
      jitBadgeEl.textContent = allExact ? "LIVE V8: 3/3 BIT-EXACT" : "JIT CHECK FAILED";
      jitBadgeEl.className = allExact ? "pill pill-ok" : "pill pill-err";
    }
    return { ok: allExact, demos: results, swfScan };
  }

  window.runCleverFlashJit = runCleverFlashJit;
  window.loadCleverFlashDemo = loadDemo;
  window.setCleverFlashPreviewFlags = setPreviewFlags;
  window.setCleverFlashDiagFlags = setDiagFlags;
  window.inspectCleverFlashSymbols = () => currentSymbols.slice();

  function syncCanvas() {
    const dpr = Math.min(window.devicePixelRatio || 1, 2);
    const r = canvas.getBoundingClientRect();
    const tw = Math.max(800, Math.round(r.width * dpr));
    const th = Math.max(500, Math.round(r.height * dpr));
    if (canvas.width !== tw || canvas.height !== th) {
      canvas.width = tw;
      canvas.height = th;
    }
  }
  syncCanvas();
  window.addEventListener("resize", syncCanvas);

  canvas.addEventListener("pointermove", (e) => {
    const r = canvas.getBoundingClientRect();
    const dprX = canvas.width / Math.max(1, r.width);
    const dprY = canvas.height / Math.max(1, r.height);
    const px = (e.clientX - r.left) * dprX;
    const py = (e.clientY - r.top) * dprY;
    const vp = renderer.vp;
    const sr = renderer.stageRect;
    mouseX = sr.minX + ((px - vp.x) / Math.max(1, vp.w)) * sr.w;
    mouseY = sr.minY + ((py - vp.y) / Math.max(1, vp.h)) * sr.h;
  });
  canvas.addEventListener("pointerdown", () => {
    audio.unlock();
    if (typeof canvas.focus === "function") canvas.focus();
    mouseBtns |= 1;
  });
  window.addEventListener("pointerup", () => { mouseBtns &= ~1; });

  document.getElementById("btn-demo0").onclick = () => loadDemo(0);
  document.getElementById("btn-demo1").onclick = () => loadDemo(1);
  document.getElementById("btn-demo2").onclick = () => loadDemo(2);
  document.getElementById("btn-demo3").onclick = () => loadDemo(3);
  const btnDemo4 = document.getElementById("btn-demo4");
  if (btnDemo4) btnDemo4.onclick = () => loadDemo(4);
  const btnDemo5 = document.getElementById("btn-demo5");
  if (btnDemo5) btnDemo5.onclick = () => loadDemo(5);

  document.getElementById("btn-play").onclick = () => {
    audio.unlock();
    pendingCtrl |= 1;
    if (typeof canvas.focus === "function") canvas.focus();
  };
  document.getElementById("btn-step").onclick = () => {
    audio.unlock();
    pendingCtrl |= 2;
    if (typeof canvas.focus === "function") canvas.focus();
  };
  document.getElementById("btn-reset").onclick = () => {
    audio.unlock();
    audio.reset();
    ioEngine.reset();
    keyEventQueue = [];
    pendingCtrl |= 8;
    clearTraces();
    if (typeof canvas.focus === "function") canvas.focus();
  };
  if (btnMute) {
    btnMute.onclick = () => {
      const m = audio.toggleMute();
      btnMute.textContent = m ? "Audio: Muted" : "Audio: On";
      btnMute.classList.toggle("muted", m);
    };
  }
  if (btnPreviewSym) {
    updatePreviewButtonUi();
    btnPreviewSym.onclick = () => {
      audio.unlock();
      previewModeIdx = (previewModeIdx + 1) % PREVIEW_MODES.length;
      previewFlags = PREVIEW_MODES[previewModeIdx].flags;
      updatePreviewButtonUi();
      if (sessionId || (metaH && bodyH && stateH)) {
        pendingCtrl |= 8;
      }
      if (typeof canvas.focus === "function") canvas.focus();
    };
  }
  const btnRunJit = document.getElementById("btnRunJit");
  if (btnRunJit) {
    btnRunJit.onclick = () => {
      runCleverFlashJit().catch((err) => {
        if (jitLogEl) jitLogEl.textContent = `JIT Error: ${err.message}`;
        console.error(err);
      });
    };
  }
  const clearBtn = document.getElementById("btn-clear-trace");
  if (clearBtn) clearBtn.onclick = () => clearTraces();
  if (chkDiagWarn) {
    chkDiagWarn.onchange = () => {
      diagWarnEnabled = !!chkDiagWarn.checked;
      if (typeof canvas.focus === "function") canvas.focus();
    };
  }
  if (chkDiagVerbose) {
    chkDiagVerbose.onchange = () => {
      diagVerboseEnabled = !!chkDiagVerbose.checked;
      if (typeof canvas.focus === "function") canvas.focus();
    };
  }

  document.getElementById("swf-file").onchange = async (e) => {
    audio.unlock();
    const f = e.target.files?.[0];
    if (!f) return;
    loadSwfBytes(new Uint8Array(await f.arrayBuffer()), f.name);
    if (typeof canvas.focus === "function") canvas.focus();
  };

  function isStageTypingActive() {
    const active = document.activeElement;
    if (!active || active === document.body || active === canvas) return true;
    const tag = active.tagName;
    return tag !== "INPUT" && tag !== "TEXTAREA" && tag !== "SELECT";
  }

  const CTRL_FLAG_KEY_UP = 0x10;

  function queueKeyEvent(keyCode, charCode, shiftDown, ctrlDown, isUp = false) {
    if (keyEventQueue.length >= 64) keyEventQueue.shift();
    keyEventQueue.push({
      keyCode: keyCode & 0xFFFF,
      charCode: charCode & 0xFFFF,
      shiftDown: !!shiftDown,
      ctrlDown: !!ctrlDown,
      isUp: !!isUp,
    });
  }

  window.addEventListener("keydown", (e) => {
    audio.unlock();
    const bit = KEY_CODE_BITS[e.code] || 0;
    if (bit) {
      keysMask = (keysMask | bit) >>> 0;
      if (e.code.startsWith("Arrow") || e.code === "Space") e.preventDefault();
    }
    if (!isStageTypingActive()) return;

    const shiftDown = !!e.shiftKey;
    const ctrlDown = !!(e.ctrlKey || e.metaKey);

    if (MODIFIER_ONLY_KEYS.has(e.key)) return;

    if (ctrlDown && (e.key === "a" || e.key === "A")) {
      if (document.activeElement === canvas) e.preventDefault();
      queueKeyEvent(65, 1, shiftDown, true);
      return;
    }

    if (e.key === "Backspace") {
      e.preventDefault();
      queueKeyEvent(8, 8, shiftDown, ctrlDown);
    } else if (e.key === "Delete") {
      e.preventDefault();
      queueKeyEvent(46, 0, shiftDown, ctrlDown);
    } else if (e.key === "Enter") {
      if (document.activeElement === canvas) e.preventDefault();
      queueKeyEvent(13, 13, shiftDown, ctrlDown);
    } else if (e.key === "ArrowLeft") {
      queueKeyEvent(37, 0, shiftDown, ctrlDown);
    } else if (e.key === "ArrowRight") {
      queueKeyEvent(39, 0, shiftDown, ctrlDown);
    } else if (e.key === "Home") {
      if (document.activeElement === canvas) e.preventDefault();
      queueKeyEvent(36, 0, shiftDown, ctrlDown);
    } else if (e.key === "End") {
      if (document.activeElement === canvas) e.preventDefault();
      queueKeyEvent(35, 0, shiftDown, ctrlDown);
    } else if (e.key.length === 1 && !ctrlDown && !e.altKey) {
      const ch = e.key.charCodeAt(0);
      if (ch >= 32 && ch <= 0xFFFF && ch !== 127) {
        if (ch === 32 && document.activeElement === canvas) e.preventDefault();
        queueKeyEvent(e.keyCode || ch, ch, shiftDown, false);
      }
    } else {
      const kc = (e.keyCode || 0) & 0xFFFF;
      if (kc > 0) queueKeyEvent(kc, 0, shiftDown, ctrlDown);
    }
  });
  window.addEventListener("keyup", (e) => {
    const bit = KEY_CODE_BITS[e.code] || 0;
    if (bit) keysMask = (keysMask & ~bit) >>> 0;
    if (!isStageTypingActive()) return;
    if (MODIFIER_ONLY_KEYS.has(e.key)) return;
    const shiftDown = !!e.shiftKey;
    const ctrlDown = !!(e.ctrlKey || e.metaKey);
    let kc = (e.keyCode || 0) & 0xFFFF;
    let cc = 0;
    if (e.key === "Backspace") { kc = 8; cc = 8; }
    else if (e.key === "Delete") { kc = 46; }
    else if (e.key === "Enter") { kc = 13; cc = 13; }
    else if (e.key === "Escape") { kc = 27; cc = 27; }
    else if (e.key.length === 1 && !ctrlDown && !e.altKey) {
      const ch = e.key.charCodeAt(0);
      if (ch >= 32 && ch <= 0xFFFF && ch !== 127) {
        cc = ch;
        if (!kc) kc = ch;
      }
    }
    if (kc > 0 || cc > 0) queueKeyEvent(kc, cc, shiftDown, ctrlDown, true);
  });
  window.addEventListener("blur", () => {
    keysMask = 0;
    keyEventQueue = [];
  });
  window.addEventListener("dragover", (e) => e.preventDefault());
  window.addEventListener("drop", async (e) => {
    e.preventDefault();
    audio.unlock();
    const f = e.dataTransfer?.files?.[0];
    if (!f) return;
    loadSwfBytes(new Uint8Array(await f.arrayBuffer()), f.name);
    if (typeof canvas.focus === "function") canvas.focus();
  });

  const initialSwfUrl = bootParams.get("swf") || bootCfg.swfUrl || "";
  const initialDemoParam = bootParams.get("demo");
  if (initialSwfUrl) {
    try {
      const swfRes = await fetch(initialSwfUrl);
      if (!swfRes.ok) throw new Error(`HTTP ${swfRes.status}`);
      const swfAb = await swfRes.arrayBuffer();
      const swfName = initialSwfUrl.split(/[/?#]/).filter(Boolean).pop() || "movie.swf";
      loadSwfBytes(new Uint8Array(swfAb), swfName);
    } catch (err) {
      appendTraceText(`[CF:ERR:IO] Failed to load ?swf=${initialSwfUrl}: ${err.message}`);
      statusEl.textContent = `Load error (${initialSwfUrl}): ${err.message}`;
    }
  } else if (initialDemoParam !== null && initialDemoParam !== "") {
    loadDemo(Number(initialDemoParam) || 0);
  } else {
    const modeTag = hasSession ? " · Session" : (hasStepBank ? " · Bank" : "");
    statusEl.textContent = `CleverFlash ${verStr} (${(wasmBuf.byteLength / 1024).toFixed(1)} KB WASM${modeTag}) · Ready`;
    statsEl.textContent = "No SWF loaded — open or drop a .swf file, or choose a demo above.";
  }

  if (typeof window !== "undefined") {
    window.cleverFlashApp = {
      ioEngine,
      loadSwfBytes,
      loadDemo,
      setSocketProxy: (spec) => {
        const rules = ioEngine.setSocketProxy(spec);
        refreshProxyHud();
        return rules;
      },
      setSocketTransport: (transport) => ioEngine.setSocketTransport(transport),
    };
  }

  let lastTs = performance.now();
  let hudTs = lastTs, frames = 0;

  function tick(ts) {
    const dtMs = Math.min(200, Math.max(0, ts - lastTs));
    lastTs = ts;

    if (sessionId || (metaH && bodyH && stateH)) {
      let ctrl = pendingCtrl;
      pendingCtrl = 0;

      const kev = keyEventQueue.length > 0 ? keyEventQueue.shift() : null;
      const stepKeyCode = kev ? kev.keyCode : 0;
      const stepCharCode = kev ? kev.charCode : 0;
      if (kev && kev.isUp) ctrl |= CTRL_FLAG_KEY_UP;
      let stepKeysMask = keysMask >>> 0;
      if (kev) {
        if (kev.shiftDown) stepKeysMask = (stepKeysMask | (1 << 6)) >>> 0;
        if (kev.ctrlDown) stepKeysMask = (stepKeysMask | (1 << 7)) >>> 0;
      }

      let envH;
      let usedSession = false;
      let usedBank = false;
      if (sessionId) {
        usedSession = true;
        const ioIn = ioEngine.drainEncodedResponses();
        let ioInH = emptyBytesH;
        let tempIoH = 0;
        if (ioIn.byteLength > 0) {
          tempIoH = allocBytes(ex, ioIn);
          ioInH = tempIoH;
        }
        const ip = ex.clv_bytes_data(ioInH) >>> 0;
        const il = ex.clv_bytes_len(ioInH);
        envH = ex.cfSessionStep(
          sessionId >>> 0,
          f32Bits(dtMs), f32Bits(mouseX), f32Bits(mouseY),
          mouseBtns, ctrl, stepKeysMask,
          stepKeyCode, stepCharCode,
          ip, il, getEffectivePreviewFlags()
        );
        if (tempIoH) ex.clv_drop(tempIoH);
      } else {
        const mp = ex.clv_bytes_data(metaH) >>> 0, ml = ex.clv_bytes_len(metaH);
        const bp = ex.clv_bytes_data(bodyH) >>> 0, bl = ex.clv_bytes_len(bodyH);
        const sp = ex.clv_bytes_data(stateH) >>> 0, sl = ex.clv_bytes_len(stateH);
        if (hasStepBank) {
          usedBank = true;
          const ioIn = ioEngine.drainEncodedResponses();
          let ioInH = emptyBytesH;
          let tempIoH = 0;
          if (ioIn.byteLength > 0) {
            tempIoH = allocBytes(ex, ioIn);
            ioInH = tempIoH;
          }
          const cbH = childBankH || emptyBytesH;
          const cbp = ex.clv_bytes_data(cbH) >>> 0;
          const cbl = ex.clv_bytes_len(cbH);
          const ip = ex.clv_bytes_data(ioInH) >>> 0;
          const il = ex.clv_bytes_len(ioInH);
          envH = ex.cfStepFrameBank(
            mp, ml, bp, bl, sp, sl, cbp, cbl,
            f32Bits(dtMs), f32Bits(mouseX), f32Bits(mouseY),
            mouseBtns, ctrl, stepKeysMask,
            stepKeyCode, stepCharCode,
            ip, il, getEffectivePreviewFlags()
          );
          if (tempIoH) ex.clv_drop(tempIoH);
        } else if (hasStepEx) {
          const ioIn = ioEngine.drainEncodedResponses();
          let ioInH = emptyBytesH;
          let tempIoH = 0;
          if (ioIn.byteLength > 0) {
            tempIoH = allocBytes(ex, ioIn);
            ioInH = tempIoH;
          }
          const ip = ex.clv_bytes_data(ioInH) >>> 0;
          const il = ex.clv_bytes_len(ioInH);
          envH = ex.cfStepFrameEx(
            mp, ml, bp, bl, sp, sl,
            f32Bits(dtMs), f32Bits(mouseX), f32Bits(mouseY),
            mouseBtns, ctrl, stepKeysMask,
            stepKeyCode, stepCharCode,
            ip, il, getEffectivePreviewFlags()
          );
          if (tempIoH) ex.clv_drop(tempIoH);
        } else {
          envH = ex.cfStepFrame(
            mp, ml, bp, bl, sp, sl,
            f32Bits(dtMs), f32Bits(mouseX), f32Bits(mouseY),
            mouseBtns, ctrl, stepKeysMask, stepKeyCode
          );
        }
      }

      const ep = ex.clv_bytes_data(envH) >>> 0;
      const el = Number(ex.clv_bytes_len(envH));
      const dv = new DataView(ex.memory.buffer, ep, el);
      const hdrSize = usedBank ? 32 : (usedSession || isV4 ? 28 : (isV3 ? 24 : 20));

      if (el >= hdrSize && dv.getUint32(0, true) === 0x52464643) {
        const nsl = dv.getUint32(4, true);
        const cl = dv.getUint32(8, true);
        const tl = dv.getUint32(12, true);
        const trl = dv.getUint32(16, true);
        const al = (usedSession || isV3) ? dv.getUint32(20, true) : 0;
        const iol = (usedSession || isV4) ? dv.getUint32(24, true) : 0;
        const ncbl = usedBank ? dv.getUint32(28, true) : 0;

        const raw = new Uint8Array(ex.memory.buffer, ep, el);
        const offState = hdrSize;
        const offCmd = offState + nsl;
        const offTel = offCmd + cl;
        const offTrace = offTel + tl;
        const offAudio = offTrace + trl;
        const offIoOut = offAudio + al;
        const offChildBank = offIoOut + iol;

        if (offChildBank + ncbl <= el) {
          const nextState = (!usedSession && nsl > 0) ? new Uint8Array(raw.subarray(offState, offCmd)) : null;
          const bankDelta = ncbl > 0 ? new Uint8Array(raw.subarray(offChildBank, offChildBank + ncbl)) : null;
          const cmd = raw.subarray(offCmd, offTel);
          const tel = decodeTel(raw.subarray(offTel, offTrace));
          if (trl > 0) {
            const trTxt = textDec.decode(raw.subarray(offTrace, offAudio));
            appendTraceText(trTxt);
          }
          if (al >= 4) {
            audio.pushStereoI16(raw.subarray(offAudio, offIoOut));
          }
          if (iol >= 10) {
            ioEngine.handleRequestBytes(raw.subarray(offIoOut, offChildBank));
          }

          renderer.execute(cmd);
          ex.clv_drop(envH);
          if (!usedSession && nextState) {
            ex.clv_drop(stateH);
            stateH = allocBytes(ex, nextState);
          }
          if (bankDelta) {
            const deltaH = allocBytes(ex, bankDelta);
            const curBankH = childBankH || emptyBytesH;
            const cbp2 = ex.clv_bytes_data(curBankH) >>> 0;
            const cbl2 = ex.clv_bytes_len(curBankH);
            const dp2 = ex.clv_bytes_data(deltaH) >>> 0;
            const dl2 = ex.clv_bytes_len(deltaH);
            const mergedH = ex.cfMergeChildBank(cbp2, cbl2, dp2, dl2);
            ex.clv_drop(deltaH);
            if (childBankH) ex.clv_drop(childBankH);
            if (ex.clv_bytes_len(mergedH) === 0n) {
              ex.clv_drop(mergedH);
              childBankH = 0;
            } else {
              childBankH = mergedH;
            }
          }

          frames++;
          if (ts - hudTs >= 250) {
            const fps = (frames * 1000) / (ts - hudTs);
            const wasmMb = (ex.memory.buffer.byteLength / (1024 * 1024)).toFixed(2);
            statsEl.textContent =
              `${currentLabel} · SWF v${tel.swfVersion} ${tel.isAvm2 ? "AVM2" : "AVM1"} · ` +
              `Frame ${tel.curFrame + 1}/${tel.totalFrames} · ${fps.toFixed(0)} FPS · ` +
              `WASM Heap ${wasmMb} MB · LRU ${(tel.lruUsed / 1024).toFixed(1)} KB · ` +
              `Draws ${tel.drawCalls} · Curves ${tel.visibleCurves} · ` +
              `VM ${vmModeLabel(tel.vmMode)} (${tel.vmOpsExecuted} ops, ${tel.vmTraceCount} traces)`;
            if (badgeFiltersEl) badgeFiltersEl.textContent = `Filters: ${tel.filterPassCount}`;
            if (badgeS3dEl) badgeS3dEl.textContent = `Stage3D Draws: ${tel.stage3dDrawCalls}`;
            if (badgeAudioEl) badgeAudioEl.textContent = `Audio Ch: ${tel.audioActiveChannels}`;
            if (badgeChildSwfsEl) badgeChildSwfsEl.textContent = `Child SWFs: ${tel.childSwfCount}`;
            if (badgeHostIoEl) {
              const activeIo = tel.pendingIoCount + ioEngine.inFlightCount;
              badgeHostIoEl.textContent =
                ioEngine.totalHandled > 0
                  ? `Host I/O: ${activeIo} (${ioEngine.totalHandled})`
                  : `Host I/O: ${activeIo}`;
            }
            hudTs = ts;
            frames = 0;
          }
        } else {
          ex.clv_drop(envH);
        }
      } else {
        ex.clv_drop(envH);
      }
    }
    requestAnimationFrame(tick);
  }
  requestAnimationFrame(tick);
}

if (typeof document !== "undefined" && document.getElementById("stage") && !globalThis.__CLEVERFLASH_EXTENSION_PLAYER__) {
  boot().catch((err) => {
    const statusEl = document.getElementById("status");
    if (statusEl) statusEl.textContent = `Error: ${err.message}`;
    console.error(err);
  });
}
