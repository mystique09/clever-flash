// CleverFlash Electrobun WebView Player
// Connects WebGL2FlashRenderer + persistent WASM session to the in-process Bun
// loopback HTTP proxy (/proxy?url=...) and WebSocket-to-TCP bridge (/ws?host=...&port=...).

globalThis.__CLEVERFLASH_EXTENSION_PLAYER__ = true;

import { WebGL2FlashRenderer } from "/runtime/webgl2_renderer.mjs";
import { createFlashRenderer } from "/runtime/webgpu_renderer.mjs";
import { BrowserCfioEngine, decodeTel } from "/runtime/app.mjs";

const f32Buf = new Float32Array(1);
const u32Buf = new Uint32Array(f32Buf.buffer);
const f32Bits = (v) => { f32Buf[0] = v; return u32Buf[0] >>> 0; };
const traceDec = new TextDecoder();

function allocBytes(ex, u8) {
  const h = ex.clv_bytes_new(BigInt(u8.byteLength));
  const ptr = ex.clv_bytes_data(h) >>> 0;
  if (u8.byteLength > 0) new Uint8Array(ex.memory.buffer, ptr, u8.byteLength).set(u8);
  return h;
}

class ElectrobunAudioRing {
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

class ElectrobunCfioEngine extends BrowserCfioEngine {
  constructor(logFn, targetEl, options = {}) {
    super(logFn, targetEl, options);
    this.baseUrl = options.baseUrl || "";
    this.httpProxyBase = options.httpProxyBase || "/proxy";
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

  handleHttp(req) {
    const gen = this.sessionGen;
    const resolved = this._resolveUrl(req.url);
    if (!/^https?:\/\//i.test(resolved)) {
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
      return;
    }

    const method = req.method === 1 ? "POST" : "GET";
    const headers = {};
    if (req.contentType) headers["Content-Type"] = req.contentType;
    const proxyUrl = `${this.httpProxyBase}?url=${encodeURIComponent(resolved)}`;

    this.inFlightHttp++;
    fetch(proxyUrl, {
      method,
      headers,
      body: (method === "POST" && req.body && req.body.byteLength > 0) ? req.body : undefined,
    })
      .then(async (res) => {
        const ab = await res.arrayBuffer();
        this.inFlightHttp = Math.max(0, this.inFlightHttp - 1);
        if (gen !== this.sessionGen) return;
        const finalUrl = res.headers.get("X-CF-Final-URL") || resolved;
        this.pendingIoResps.push({
          kind: 1,
          reqId: req.reqId,
          ownerKind: req.ownerKind,
          ownerObjId: req.ownerObjId,
          statusCode: res.status & 0xFFFF,
          ok: res.ok ? 1 : 0,
          finalUrl,
          body: new Uint8Array(ab),
        });
      })
      .catch(() => {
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

function parseFlashVars(qs) {
  const out = {};
  if (!qs) return out;
  for (const [k, v] of new URLSearchParams(qs).entries()) out[k] = v;
  return out;
}

async function boot() {
  const cfgResp = await fetch("/config.json", { cache: "no-store" });
  const cfg = cfgResp.ok ? await cfgResp.json() : {};

  if (cfg.windowTitle) document.title = cfg.windowTitle;
  if (cfg.showToolbar === false) document.body.classList.add("no-toolbar");
  if (cfg.showHud === false) document.body.classList.add("no-hud");

  const debugLogs = cfg.debugLogs === true;
  const httpProxyBase = cfg.httpProxyBase || "/proxy";
  const wsProxyUrl = cfg.wsProxyUrl || "";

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

  setHud("Loading CleverFlash WebAssembly runtime...");
  const wasmResp = await fetch("/runtime/clever_flash.wasm");
  if (!wasmResp.ok) {
    throw new Error(`Failed to fetch /runtime/clever_flash.wasm (${wasmResp.status}). Run 'bun run sync' first.`);
  }
  const wasmBuf = await wasmResp.arrayBuffer();
  const { instance } = await WebAssembly.instantiate(wasmBuf, {});
  const ex = instance.exports;

  const renderer = await createFlashRenderer(canvas, WebGL2FlashRenderer, cfg.renderer || "auto");
  const gpuLabel = renderer.backend === "webgpu" ? "WebGPU" : "WebGL2";
  const audio = new ElectrobunAudioRing();
  const ioEngine = new ElectrobunCfioEngine(
    (line) => { if (debugLogs) console.log("[CleverFlash]", line); },
    canvas,
    { socketProxy: wsProxyUrl, httpProxyBase }
  );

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
  if (typeof ResizeObserver === "function") {
    new ResizeObserver(syncCanvasSize).observe(canvas);
  }

  function clientToStage(clientX, clientY) {
    const rect = canvas.getBoundingClientRect();
    const dprX = canvas.width / Math.max(1, rect.width);
    const dprY = canvas.height / Math.max(1, rect.height);
    const px = (clientX - rect.left) * dprX;
    const py = (clientY - rect.top) * dprY;
    const vp = renderer.vp || { x: 0, y: 0, w: canvas.width, h: canvas.height };
    const sr = renderer.stageRect || { minX: 0, minY: 0, w: 800, h: 500 };
    return [
      sr.minX + ((px - vp.x) / Math.max(1, vp.w)) * sr.w,
      sr.minY + ((py - vp.y) / Math.max(1, vp.h)) * sr.h,
    ];
  }

  canvas.addEventListener("pointermove", (e) => {
    const [x, y] = clientToStage(e.clientX, e.clientY);
    mouseX = x; mouseY = y;
  });
  canvas.addEventListener("pointerdown", (e) => {
    audio.unlock();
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
      playerType: "Desktop",
      sandboxType: swfUrl && /^https?:/i.test(swfUrl) ? "remote" : "localWithNetwork",
      url: swfUrl || `http://127.0.0.1/${encodeURIComponent(label || "movie.swf")}`,
      parameters: flashvarsObj || {},
    });
    setHud(`Loaded ${label}`);
  }

  async function loadSwfUrl(url, baseUrl = "", flashvarsQs = "") {
    setHud(`Downloading ${url}...`);
    showOverlay("Loading SWF...");
    const resp = await fetch(`${httpProxyBase}?url=${encodeURIComponent(url)}`);
    if (!resp.ok) {
      const msg = `Failed to load SWF (${resp.status})`;
      setHud(msg);
      showOverlay(msg);
      return;
    }
    const bytes = new Uint8Array(await resp.arrayBuffer());
    showOverlay("");
    const finalUrl = resp.headers.get("X-CF-Final-URL") || url;
    const label = finalUrl.split("/").pop().split("?")[0] || "movie.swf";
    loadSwfBytes(bytes, label, finalUrl, baseUrl, parseFlashVars(flashvarsQs));
  }

  if (btnLoad && urlInput) {
    const go = () => { const u = urlInput.value.trim(); if (u) void loadSwfUrl(u); };
    btnLoad.addEventListener("click", go);
    urlInput.addEventListener("keydown", (e) => { if (e.key === "Enter") go(); });
  }
  if (fileInput) {
    fileInput.addEventListener("change", async () => {
      const f = fileInput.files && fileInput.files[0];
      if (!f) return;
      audio.unlock();
      loadSwfBytes(new Uint8Array(await f.arrayBuffer()), f.name, "", "", {});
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

  window.addEventListener("dragover", (e) => e.preventDefault());
  window.addEventListener("drop", async (e) => {
    e.preventDefault();
    const f = e.dataTransfer && e.dataTransfer.files && e.dataTransfer.files[0];
    if (!f) return;
    audio.unlock();
    loadSwfBytes(new Uint8Array(await f.arrayBuffer()), f.name, "", "", {});
    canvas.focus();
  });

  if (cfg.swfUrl) {
    if (urlInput) urlInput.value = cfg.swfUrl;
    await loadSwfUrl(cfg.swfUrl, cfg.baseUrl || "", cfg.flashvars || "");
  } else {
    setHud("CleverFlash · Ready (in-process Bun WS-TCP bridge active)");
  }

  let lastTs = performance.now();
  let hudTs = lastTs;
  let frames = 0;
  let wasmMsAcc = 0;
  let gpuMsAcc = 0;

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

      const t0 = performance.now();
      const envH = ex.cfSessionStep(
        sessionId,
        f32Bits(dt), f32Bits(evX), f32Bits(evY),
        evBtns, ctrl, keysMask, keyCode, charCode,
        ex.clv_bytes_data(effIoH) >>> 0, ex.clv_bytes_len(effIoH),
        debugLogs ? 0x04 : 0x00
      );
      wasmMsAcc += (performance.now() - t0);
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
            if (debugLogs && trl > 0) {
              const txt = traceDec.decode(raw.subarray(offTrace, offAudio));
              for (const line of txt.split("\n")) {
                if (line) console.log("[CleverFlash]", line);
              }
            }
            if (al >= 4) audio.pushStereoI16(raw.subarray(offAudio, offIo));
            if (iol >= 10) ioEngine.handleRequestBytes(raw.subarray(offIo, offIo + iol));
            const g0 = performance.now();
            renderer.execute(cmd);
            gpuMsAcc += (performance.now() - g0);
            if (tel.drawCalls === 0 && ioEngine.inFlightCount > 0) {
              showOverlay("Loading assets...");
            } else if (overlayStatus && overlayStatus.textContent === "Loading assets...") {
              showOverlay("");
            }
            frames++;
            if (ts - hudTs >= 350) {
              const fps = (frames * 1000) / Math.max(1, ts - hudTs);
              const wasmMs = wasmMsAcc / Math.max(1, frames);
              const gpuMs = gpuMsAcc / Math.max(1, frames);
              const wasmMb = (ex.memory.buffer.byteLength / (1024 * 1024)).toFixed(1);
              const lruMb = (tel.lruUsed / (1024 * 1024)).toFixed(1);
              setHud(
                `${currentLabel} (${gpuLabel}) · SWF v${tel.swfVersion} ${tel.isAvm2 ? "AVM2" : "AVM1"} · ` +
                `${fps.toFixed(0)} FPS (WASM ${wasmMs.toFixed(1)}ms / GPU ${gpuMs.toFixed(1)}ms) · ` +
                `WASM ${wasmMb} MB · LRU ${lruMb} MB · Draws ${tel.drawCalls} · ` +
                `Tris ${tel.visibleTris} · Filt ${tel.filterPassCount} · Child ${tel.childSwfCount}`
              );
              hudTs = ts;
              frames = 0;
              wasmMsAcc = 0;
              gpuMsAcc = 0;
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

boot().catch((err) => {
  const hud = document.getElementById("hudBar");
  if (hud) hud.textContent = `Error: ${err instanceof Error ? err.message : String(err)}`;
  console.error(err);
});
