// CleverFlash MV3 Extension Player (Embedded & Standalone Tab)
// Shares WebGL2FlashRenderer + BrowserCfioEngine + persistent WASM session runtime.

globalThis.__CLEVERFLASH_EXTENSION_PLAYER__ = true;

import { WebGL2FlashRenderer } from "./webgl2_renderer.mjs";
import { BrowserCfioEngine, decodeTel } from "./app.mjs";

const f32Buf = new Float32Array(1);
const u32Buf = new Uint32Array(f32Buf.buffer);
const f32Bits = (v) => { f32Buf[0] = v; return u32Buf[0] >>> 0; };

function allocBytes(ex, u8) {
  const h = ex.clv_bytes_new(BigInt(u8.byteLength));
  const ptr = ex.clv_bytes_data(h) >>> 0;
  if (u8.byteLength > 0) new Uint8Array(ex.memory.buffer, ptr, u8.byteLength).set(u8);
  return h;
}

function base64ToBytes(b64) {
  if (!b64) return new Uint8Array(0);
  const bin = atob(b64);
  const out = new Uint8Array(bin.length);
  for (let i = 0; i < bin.length; i++) out[i] = bin.charCodeAt(i) & 0xFF;
  return out;
}

function bytesToBase64(u8) {
  if (!u8 || u8.byteLength === 0) return "";
  let bin = "";
  const chunk = 0x8000;
  for (let i = 0; i < u8.byteLength; i += chunk) {
    bin += String.fromCharCode.apply(null, u8.subarray(i, Math.min(i + chunk, u8.byteLength)));
  }
  return btoa(bin);
}

async function fetchBinaryWithExtensionFallback(url, opts = {}) {
  const method = opts.method === "POST" ? "POST" : "GET";
  const headers = {};
  if (opts.contentType) headers["Content-Type"] = opts.contentType;
  try {
    const resp = await fetch(url, {
      method,
      headers,
      body: method === "POST" ? opts.body : undefined,
      credentials: "include",
    });
    const ab = await resp.arrayBuffer();
    return { ok: resp.ok, status: resp.status, finalUrl: resp.url || url, bytes: new Uint8Array(ab) };
  } catch {
    if (typeof chrome !== "undefined" && chrome.runtime && chrome.runtime.sendMessage) {
      const res = await chrome.runtime.sendMessage({
        type: "cfFetchBinary",
        url,
        method,
        contentType: opts.contentType || "",
        bodyBase64: (method === "POST" && opts.body) ? bytesToBase64(opts.body) : "",
      });
      if (res) {
        return {
          ok: Boolean(res.ok),
          status: res.status || 0,
          finalUrl: res.finalUrl || url,
          bytes: base64ToBytes(res.dataBase64 || ""),
        };
      }
    }
    return { ok: false, status: 0, finalUrl: url, bytes: new Uint8Array(0) };
  }
}

class ExtAudioRing {
  constructor() {
    this.ctx = null;
    this.muted = false;
    this.nextPlayTime = 0;
  }
  unlock() {
    if (!this.ctx) {
      const AC = window.AudioContext || window.webkitAudioContext;
      if (AC) this.ctx = new AC({ sampleRate: 44100 });
    }
    if (this.ctx && this.ctx.state === "suspended") {
      this.ctx.resume().catch(() => {});
    }
  }
  reset() {
    this.nextPlayTime = this.ctx ? this.ctx.currentTime + 0.02 : 0;
  }
  pushStereoI16(u8) {
    if (this.muted || !this.ctx || this.ctx.state !== "running" || u8.byteLength < 4) return;
    const frames = u8.byteLength >>> 2;
    const buf = this.ctx.createBuffer(2, frames, 44100);
    const chL = buf.getChannelData(0);
    const chR = buf.getChannelData(1);
    const dv = new DataView(u8.buffer, u8.byteOffset, u8.byteLength);
    const inv = 1.0 / 32768.0;
    for (let i = 0; i < frames; i++) {
      chL[i] = dv.getInt16(i * 4, true) * inv;
      chR[i] = dv.getInt16(i * 4 + 2, true) * inv;
    }
    const src = this.ctx.createBufferSource();
    src.buffer = buf;
    src.connect(this.ctx.destination);
    const now = this.ctx.currentTime;
    if (this.nextPlayTime < now || this.nextPlayTime > now + 0.25) this.nextPlayTime = now + 0.015;
    src.start(this.nextPlayTime);
    this.nextPlayTime += frames / 44100;
  }
}

class ExtensionCfioEngine extends BrowserCfioEngine {
  constructor(logFn, targetEl, options = {}) {
    super(logFn, targetEl, options);
    this.baseUrl = options.baseUrl || "";
  }
  setBaseUrl(u) {
    this.baseUrl = u || "";
  }
  _resolveUrl(raw) {
    if (!raw) return raw;
    if (/^https?:\/\//i.test(raw)) return raw;
    if (this.baseUrl) {
      try { return new URL(raw, this.baseUrl).href; } catch {}
    }
    return raw;
  }
  _handleHttp(req) {
    const gen = this.sessionGen;
    const resolved = this._resolveUrl(req.url);
    this.inFlightHttp++;
    this.totalHandled++;
    fetchBinaryWithExtensionFallback(resolved, {
      method: req.method === 1 ? "POST" : "GET",
      contentType: req.contentType,
      body: req.body,
    }).then((res) => {
      this.inFlightHttp = Math.max(0, this.inFlightHttp - 1);
      if (gen !== this.sessionGen) return;
      this.pendingIoResps.push({
        kind: 1,
        reqId: req.reqId,
        ownerKind: req.ownerKind,
        ownerObjId: req.ownerObjId,
        statusCode: res.status || (res.ok ? 200 : 0),
        ok: res.ok ? 1 : 0,
        finalUrl: res.finalUrl || resolved,
        body: res.bytes || new Uint8Array(0),
      });
    }).catch(() => {
      this.inFlightHttp = Math.max(0, this.inFlightHttp - 1);
      if (gen !== this.sessionGen) return;
      this.pendingIoResps.push({
        kind: 1,
        reqId: req.reqId,
        ownerKind: req.ownerKind,
        ownerObjId: req.ownerObjId,
        statusCode: 0,
        ok: 0,
        finalUrl: resolved,
        body: new Uint8Array(0),
      });
    });
  }
}

function keyEventBit(code) {
  switch (code) {
    case "ArrowLeft":  return 1 << 0;
    case "ArrowRight": return 1 << 1;
    case "ArrowUp":    return 1 << 2;
    case "ArrowDown":  return 1 << 3;
    case "Space":      return 1 << 4;
    case "Enter":      return 1 << 5;
    case "ShiftLeft":
    case "ShiftRight": return 1 << 6;
    case "ControlLeft":
    case "ControlRight": return 1 << 7;
    case "KeyW": return 1 << 8;
    case "KeyA": return 1 << 9;
    case "KeyS": return 1 << 10;
    case "KeyD": return 1 << 11;
    case "KeyZ": return 1 << 12;
    case "KeyX": return 1 << 13;
    default: return 0;
  }
}

function parseHashParams() {
  const raw = window.location.hash.startsWith("#")
    ? window.location.hash.slice(1)
    : window.location.search.slice(1);
  return new URLSearchParams(raw);
}

function parseFlashVars(qs) {
  const out = {};
  if (!qs) return out;
  for (const [k, v] of new URLSearchParams(qs).entries()) out[k] = v;
  return out;
}

async function bootExtensionPlayer() {
  const params = parseHashParams();
  const isEmbed = params.get("embed") === "1";
  if (isEmbed) {
    document.body.classList.remove("standalone");
    document.body.classList.add("embed");
  }

  const canvas = document.getElementById("cfStage");
  const welcomeEl = document.getElementById("welcome");
  const hudBar = document.getElementById("hudBar");
  const overlayStatus = document.getElementById("overlayStatus");
  const urlInput = document.getElementById("urlInput");
  const btnLoad = document.getElementById("btnLoad");
  const fileInput = document.getElementById("fileInput");
  const selDemo = document.getElementById("selDemo");
  const btnPlay = document.getElementById("btnPlay");
  const btnMute = document.getElementById("btnMute");

  const setHud = (msg) => { if (hudBar) hudBar.textContent = msg; };
  const showOverlay = (msg) => {
    if (!overlayStatus) return;
    if (!msg) { overlayStatus.style.display = "none"; return; }
    overlayStatus.textContent = msg;
    overlayStatus.style.display = "block";
  };

  let storedProxy = params.get("socketProxy") || "";
  if (!storedProxy && typeof chrome !== "undefined" && chrome.storage && chrome.storage.local) {
    try {
      const cfg = await chrome.storage.local.get(["socketProxy"]);
      storedProxy = String(cfg.socketProxy || "").trim();
    } catch {}
  }

  const wasmUrl = (typeof chrome !== "undefined" && chrome.runtime && chrome.runtime.getURL)
    ? chrome.runtime.getURL("clever_flash.wasm")
    : "./clever_flash.wasm";

  setHud("Loading CleverFlash WebAssembly module...");
  const wasmResp = await fetch(wasmUrl);
  if (!wasmResp.ok) throw new Error(`Failed to fetch WASM (${wasmResp.status})`);
  const wasmBuf = await wasmResp.arrayBuffer();
  const { instance } = await WebAssembly.instantiate(wasmBuf, {});
  const ex = instance.exports;
  const renderer = new WebGL2FlashRenderer(canvas);
  const audio = new ExtAudioRing();
  const ioEngine = new ExtensionCfioEngine((line) => console.log("[CleverFlash]", line), canvas, {
    socketProxy: storedProxy,
  });

  const emptyBytesH = allocBytes(ex, new Uint8Array(0));
  let sessionId = 0;
  let currentLabel = "";
  let pendingCtrl = 0;
  let keysMask = 0;
  let mouseX = -100;
  let mouseY = -100;
  let mouseBtns = 0;
  const keyQueue = [];
  const mouseQueue = [];

  function syncCanvasSize() {
    const dpr = Math.min(window.devicePixelRatio || 1, 2);
    const rect = canvas.getBoundingClientRect();
    const w = Math.max(1, Math.round(rect.width * dpr));
    const h = Math.max(1, Math.round(rect.height * dpr));
    if (canvas.width !== w || canvas.height !== h) {
      canvas.width = w;
      canvas.height = h;
    }
  }
  syncCanvasSize();
  window.addEventListener("resize", syncCanvasSize);

  function clientToStage(clientX, clientY) {
    const rect = canvas.getBoundingClientRect();
    const dpr = canvas.width / Math.max(1, rect.width);
    const px = (clientX - rect.left) * dpr;
    const py = (clientY - rect.top) * dpr;
    const sw = Math.max(1, renderer.stageW || 800);
    const sh = Math.max(1, renderer.stageH || 500);
    const sc = Math.min(canvas.width / sw, canvas.height / sh);
    const ox = (canvas.width - sw * sc) * 0.5;
    const oy = (canvas.height - sh * sc) * 0.5;
    return [
      (renderer.stageMinX || 0) + (px - ox) / Math.max(0.001, sc),
      (renderer.stageMinY || 0) + (py - oy) / Math.max(0.001, sc),
    ];
  }

  canvas.addEventListener("pointermove", (e) => {
    const [x, y] = clientToStage(e.clientX, e.clientY);
    mouseX = x; mouseY = y;
  });
  canvas.addEventListener("pointerdown", (e) => {
    audio.unlock();
    if (isEmbed && overlayStatus && overlayStatus.style.display === "block") showOverlay("");
    canvas.focus();
    const [x, y] = clientToStage(e.clientX, e.clientY);
    mouseX = x; mouseY = y;
    mouseBtns |= (e.button === 2 ? 2 : 1);
    mouseQueue.push({ x, y, btns: mouseBtns });
  });
  window.addEventListener("pointerup", (e) => {
    if (mouseBtns === 0) return;
    const [x, y] = clientToStage(e.clientX, e.clientY);
    mouseX = x; mouseY = y;
    mouseBtns &= ~(e.button === 2 ? 2 : 1);
    mouseQueue.push({ x, y, btns: mouseBtns });
  });
  canvas.addEventListener("keydown", (e) => {
    audio.unlock();
    const bit = keyEventBit(e.code);
    if (bit) keysMask |= bit;
    const kc = e.keyCode || 0;
    const ch = (e.key && e.key.length === 1 && !e.ctrlKey && !e.metaKey) ? e.key.charCodeAt(0) : 0;
    keyQueue.push({ keyCode: kc, charCode: ch, isUp: false });
    if (bit || kc === 8 || kc === 9 || kc === 32) e.preventDefault();
  });
  canvas.addEventListener("keyup", (e) => {
    const bit = keyEventBit(e.code);
    if (bit) keysMask &= ~bit;
    keyQueue.push({ keyCode: e.keyCode || 0, charCode: 0, isUp: true });
  });

  if (overlayStatus) {
    overlayStatus.addEventListener("click", () => {
      audio.unlock();
      showOverlay("");
      canvas.focus();
    });
  }

  function loadSwfBytes(u8, label, swfUrl, baseUrl, flashvarsObj) {
    if (sessionId) {
      ex.cfSessionDestroy(sessionId);
      sessionId = 0;
    }
    renderer.clearResources();
    audio.reset();
    ioEngine.reset();
    keyQueue.length = 0;
    mouseQueue.length = 0;

    const rawH = allocBytes(ex, u8);
    const sid = ex.cfSessionCreate(ex.clv_bytes_data(rawH) >>> 0, ex.clv_bytes_len(rawH));
    ex.clv_drop(rawH);
    if (!sid) {
      setHud(`Failed to load ${label}`);
      return;
    }
    sessionId = sid;
    currentLabel = label;
    if (welcomeEl) welcomeEl.classList.add("hidden");

    const effBase = baseUrl || (swfUrl ? new URL(".", swfUrl).href : "");
    ioEngine.setBaseUrl(effBase);
    ioEngine.queueHostEnvInit({
      playerType: "PlugIn",
      sandboxType: swfUrl && /^https?:/i.test(swfUrl) ? "remote" : "localWithNetwork",
      url: swfUrl || `http://localhost/${encodeURIComponent(label || "movie.swf")}`,
      parameters: flashvarsObj || {},
    });

    if (isEmbed && audio.ctx && audio.ctx.state !== "running") {
      showOverlay("Click to enable audio");
    }
    setHud(`Loaded ${label}`);
  }

  async function loadSwfUrl(url, baseUrl = "", flashvarsQs = "") {
    setHud(`Downloading ${url}...`);
    if (isEmbed) showOverlay("Loading SWF...");
    const res = await fetchBinaryWithExtensionFallback(url);
    if (!res.ok || !res.bytes || res.bytes.byteLength < 8) {
      const msg = `Failed to load SWF (${res.status || "network error"})`;
      setHud(msg);
      if (isEmbed) showOverlay(msg);
      return;
    }
    if (isEmbed) showOverlay("");
    const label = (res.finalUrl || url).split("/").pop().split("?")[0] || "movie.swf";
    loadSwfBytes(res.bytes, label, res.finalUrl || url, baseUrl, parseFlashVars(flashvarsQs));
  }

  if (btnLoad && urlInput) {
    const triggerLoad = () => {
      const u = urlInput.value.trim();
      if (u) loadSwfUrl(u);
    };
    btnLoad.addEventListener("click", triggerLoad);
    urlInput.addEventListener("keydown", (e) => { if (e.key === "Enter") triggerLoad(); });
  }
  if (fileInput) {
    fileInput.addEventListener("change", async () => {
      const f = fileInput.files && fileInput.files[0];
      if (!f) return;
      audio.unlock();
      const buf = new Uint8Array(await f.arrayBuffer());
      loadSwfBytes(buf, f.name, "", "", {});
      canvas.focus();
    });
  }
  if (selDemo) {
    selDemo.addEventListener("change", () => {
      if (selDemo.value === "") return;
      audio.unlock();
      const h = ex.cfGenerateDemoSwf(Number(selDemo.value));
      const p = ex.clv_bytes_data(h) >>> 0;
      const n = Number(ex.clv_bytes_len(h));
      const copy = new Uint8Array(new Uint8Array(ex.memory.buffer, p, n));
      ex.clv_drop(h);
      loadSwfBytes(copy, `Showcase #${selDemo.value}`, "", "", {});
      selDemo.value = "";
      canvas.focus();
    });
  }
  if (btnPlay) btnPlay.addEventListener("click", () => { pendingCtrl |= 0x01; });
  if (btnMute) {
    btnMute.addEventListener("click", () => {
      audio.muted = !audio.muted;
      btnMute.textContent = audio.muted ? "Audio: Off" : "Audio: On";
    });
  }

  // Drag & drop SWF support in standalone tab
  window.addEventListener("dragover", (e) => e.preventDefault());
  window.addEventListener("drop", async (e) => {
    e.preventDefault();
    const f = e.dataTransfer && e.dataTransfer.files && e.dataTransfer.files[0];
    if (!f) return;
    audio.unlock();
    const buf = new Uint8Array(await f.arrayBuffer());
    loadSwfBytes(buf, f.name, "", "", {});
    canvas.focus();
  });

  const initialSwf = params.get("swf");
  if (initialSwf) {
    if (urlInput) urlInput.value = initialSwf;
    await loadSwfUrl(initialSwf, params.get("base") || "", params.get("flashvars") || "");
  } else {
    setHud("CleverFlash v1.0.0 — Ready (open a .swf, enter a URL, or choose a demo)");
  }

  let lastTs = performance.now();
  let hudTs = lastTs;
  let frames = 0;

  function tick(ts) {
    const dt = Math.min(200, Math.max(0, ts - lastTs));
    lastTs = ts;
    syncCanvasSize();

    if (sessionId) {
      let ctrl = pendingCtrl;
      pendingCtrl = 0;
      let keyCode = 0, charCode = 0;
      if (keyQueue.length > 0) {
        const kv = keyQueue.shift();
        keyCode = kv.keyCode;
        charCode = kv.charCode;
        if (kv.isUp) ctrl |= 0x10;
      }
      let evX = mouseX, evY = mouseY, evBtns = mouseBtns;
      if (mouseQueue.length > 0) {
        const mv = mouseQueue.shift();
        evX = mv.x; evY = mv.y; evBtns = mv.btns;
      }

      const ioBytes = ioEngine.drainEncodedResponses();
      const ioH = ioBytes.byteLength > 0 ? allocBytes(ex, ioBytes) : 0;
      const effIoH = ioH || emptyBytesH;

      const envH = ex.cfSessionStep(
        sessionId,
        f32Bits(dt), f32Bits(evX), f32Bits(evY),
        evBtns, ctrl, keysMask, keyCode, charCode,
        ex.clv_bytes_data(effIoH) >>> 0, ex.clv_bytes_len(effIoH),
        0x04
      );
      if (ioH) ex.clv_drop(ioH);

      const ep = ex.clv_bytes_data(envH) >>> 0;
      const el = Number(ex.clv_bytes_len(envH));
      if (el >= 28) {
        const raw = new Uint8Array(ex.memory.buffer, ep, el);
        const dv = new DataView(ex.memory.buffer, ep, el);
        if (dv.getUint32(0, true) === 0x52464643) {
          const sl = dv.getUint32(4, true);
          const cl = dv.getUint32(8, true);
          const tl = dv.getUint32(12, true);
          const trl = dv.getUint32(16, true);
          const al = dv.getUint32(20, true);
          const iol = dv.getUint32(24, true);
          const offCmd = 28 + sl;
          const offTel = offCmd + cl;
          const offTrace = offTel + tl;
          const offAudio = offTrace + trl;
          const offIo = offAudio + al;
          if (offIo + iol <= el) {
            const cmd = raw.subarray(offCmd, offTel);
            const tel = decodeTel(raw.subarray(offTel, offTrace));
            if (al >= 4) audio.pushStereoI16(raw.subarray(offAudio, offIo));
            if (iol >= 10) ioEngine.handleRequestBytes(raw.subarray(offIo, offIo + iol));
            renderer.execute(cmd);
            frames++;
            if (!isEmbed && ts - hudTs >= 300) {
              const fps = (frames * 1000) / (ts - hudTs);
              const wasmMb = (ex.memory.buffer.byteLength / (1024 * 1024)).toFixed(1);
              setHud(
                `${currentLabel} · SWF v${tel.swfVersion} ${tel.isAvm2 ? "AVM2" : "AVM1"} · ` +
                `${fps.toFixed(0)} FPS · WASM ${wasmMb} MB · Draws ${tel.drawCalls} · ` +
                `Filt ${tel.filterPassCount} · Child ${tel.childSwfCount}`
              );
              hudTs = ts;
              frames = 0;
            }
          }
        }
      }
      ex.clv_drop(envH);
    }

    requestAnimationFrame(tick);
  }
  requestAnimationFrame(tick);
}

bootExtensionPlayer().catch((err) => {
  const hud = document.getElementById("hudBar");
  if (hud) hud.textContent = `Error: ${err.message}`;
  console.error(err);
});
