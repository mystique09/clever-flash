// CleverFlash MV3 Background Service Worker

const DEFAULT_SETTINGS = {
  enabled: true,
  disabledHosts: [],
  showHud: true,
  debugLogs: false,
  socketProxy: "",
};

const POLYFILL_SCRIPT_ID = "cf-plugin-polyfill";
const tabEmbedCounts = new Map();
let polyfillSyncChain = Promise.resolve();

function normalizeHost(raw) {
  const s = String(raw || "").trim().toLowerCase();
  if (!s || /[\s/*?\\#@]/.test(s)) return "";
  return s;
}

function normalizeDisabledHosts(list) {
  if (!Array.isArray(list)) return [];
  const seen = new Set();
  const out = [];
  for (const item of list) {
    const h = normalizeHost(item);
    if (h && !seen.has(h)) {
      seen.add(h);
      out.push(h);
    }
  }
  return out;
}

function syncPolyfillRegistration() {
  polyfillSyncChain = polyfillSyncChain
    .catch(() => {})
    .then(async () => {
      if (!chrome.scripting || typeof chrome.scripting.registerContentScripts !== "function") {
        return;
      }
      const cfg = await chrome.storage.local.get(["enabled", "disabledHosts"]);
      const isEnabled = cfg.enabled !== false;
      const disabledHosts = normalizeDisabledHosts(cfg.disabledHosts);

      try {
        await chrome.scripting.unregisterContentScripts({ ids: [POLYFILL_SCRIPT_ID] });
      } catch {
        // Not currently registered
      }

      if (!isEnabled) return;

      const excludeMatches = [];
      for (const host of disabledHosts) {
        excludeMatches.push(`*://${host}/*`);
      }

      const scriptDef = {
        id: POLYFILL_SCRIPT_ID,
        matches: ["<all_urls>"],
        js: ["plugin_polyfill.js"],
        runAt: "document_start",
        world: "MAIN",
        allFrames: true,
        persistAcrossSessions: true,
      };
      if (excludeMatches.length > 0) {
        scriptDef.excludeMatches = excludeMatches;
      }

      try {
        await chrome.scripting.registerContentScripts([scriptDef]);
      } catch {
        // Fallback without excludeMatches if any host pattern was rejected by the browser
        delete scriptDef.excludeMatches;
        await chrome.scripting.registerContentScripts([scriptDef]).catch(() => {});
      }
    });
  return polyfillSyncChain;
}

chrome.runtime.onInstalled.addListener(async () => {
  const cur = await chrome.storage.local.get(Object.keys(DEFAULT_SETTINGS));
  const next = {};
  for (const [k, v] of Object.entries(DEFAULT_SETTINGS)) {
    if (cur[k] === undefined) next[k] = v;
  }
  if (Object.keys(next).length > 0) {
    await chrome.storage.local.set(next);
  }
  await syncPolyfillRegistration();
});

chrome.runtime.onStartup.addListener(() => {
  void syncPolyfillRegistration();
});

if (chrome.storage && chrome.storage.onChanged) {
  chrome.storage.onChanged.addListener((changes, area) => {
    if (area === "local" && (changes.enabled || changes.disabledHosts)) {
      void syncPolyfillRegistration();
    }
  });
}

chrome.tabs.onRemoved.addListener((tabId) => {
  tabEmbedCounts.delete(tabId);
});

chrome.tabs.onUpdated.addListener((tabId, info) => {
  if (info.status === "loading") {
    tabEmbedCounts.delete(tabId);
    chrome.action.setBadgeText({ tabId, text: "" }).catch(() => {});
  }
});

function arrayBufferToBase64(buf) {
  const u8 = new Uint8Array(buf);
  let bin = "";
  const chunk = 0x8000;
  for (let i = 0; i < u8.byteLength; i += chunk) {
    bin += String.fromCharCode.apply(null, u8.subarray(i, Math.min(i + chunk, u8.byteLength)));
  }
  return btoa(bin);
}

chrome.runtime.onMessage.addListener((msg, sender, sendResponse) => {
  if (!msg || typeof msg !== "object") return false;

  if (msg.type === "cfReportEmbeds") {
    const tabId = sender.tab ? sender.tab.id : null;
    if (tabId != null) {
      const prev = tabEmbedCounts.get(tabId) || 0;
      const total = msg.reset ? (msg.count || 0) : prev + (msg.count || 0);
      tabEmbedCounts.set(tabId, total);
      chrome.action.setBadgeBackgroundColor({ tabId, color: "#0284c7" }).catch(() => {});
      chrome.action.setBadgeText({ tabId, text: total > 0 ? String(total) : "" }).catch(() => {});
    }
    sendResponse({ ok: true });
    return false;
  }

  if (msg.type === "cfGetTabStatus") {
    const count = msg.tabId != null ? (tabEmbedCounts.get(msg.tabId) || 0) : 0;
    sendResponse({ count });
    return false;
  }

  if (msg.type === "cfSyncPolyfill") {
    syncPolyfillRegistration()
      .then(() => sendResponse({ ok: true }))
      .catch((err) => sendResponse({ ok: false, error: String(err && err.message ? err.message : err) }));
    return true;
  }

  if (msg.type === "cfFetchBinary") {
    const url = String(msg.url || "");
    const method = msg.method === "POST" ? "POST" : "GET";
    const headers = {};
    if (msg.contentType) headers["Content-Type"] = msg.contentType;
    let body = undefined;
    if (method === "POST" && msg.bodyBase64) {
      const bin = atob(msg.bodyBase64);
      const u8 = new Uint8Array(bin.length);
      for (let i = 0; i < bin.length; i++) u8[i] = bin.charCodeAt(i) & 0xFF;
      body = u8;
    }
    fetch(url, { method, headers, body, credentials: "include" })
      .then(async (resp) => {
        const ab = await resp.arrayBuffer();
        sendResponse({
          ok: resp.ok,
          status: resp.status,
          finalUrl: resp.url || url,
          dataBase64: arrayBufferToBase64(ab),
        });
      })
      .catch((err) => {
        sendResponse({
          ok: false,
          status: 0,
          finalUrl: url,
          error: String(err && err.message ? err.message : err),
        });
      });
    return true;
  }

  return false;
});

// Relay WebSocket connections through the extension service worker so embedded
// players on HTTPS pages can reach loopback ws://127.0.0.1 bridges without
// triggering top-frame Mixed Content blocks.
chrome.runtime.onConnect.addListener((port) => {
  if (port.name !== "cf-ws-relay") return;
  let ws = null;
  let closed = false;

  const safePost = (msg) => {
    if (closed) return;
    try { port.postMessage(msg); } catch {}
  };

  port.onMessage.addListener((msg) => {
    if (!msg || typeof msg !== "object") return;
    if (msg.type === "connect") {
      try {
        ws = new WebSocket(String(msg.url || ""));
        ws.binaryType = "arraybuffer";
      } catch (err) {
        safePost({ type: "error", message: String(err && err.message ? err.message : err) });
        return;
      }
      ws.onopen = () => safePost({ type: "open" });
      ws.onmessage = (ev) => {
        if (ev.data instanceof ArrayBuffer) {
          safePost({ type: "data", base64: arrayBufferToBase64(ev.data) });
        } else if (typeof ev.data === "string") {
          const enc = new TextEncoder().encode(ev.data);
          safePost({ type: "data", base64: arrayBufferToBase64(enc.buffer) });
        } else if (ev.data && typeof ev.data.arrayBuffer === "function") {
          ev.data.arrayBuffer().then((ab) => {
            safePost({ type: "data", base64: arrayBufferToBase64(ab) });
          }).catch(() => {});
        }
      };
      ws.onerror = () => safePost({ type: "error", message: "WebSocket connection failed" });
      ws.onclose = () => safePost({ type: "close" });
    } else if (msg.type === "send" && ws && ws.readyState === WebSocket.OPEN) {
      try {
        const bin = atob(String(msg.base64 || ""));
        const u8 = new Uint8Array(bin.length);
        for (let i = 0; i < bin.length; i++) u8[i] = bin.charCodeAt(i) & 0xFF;
        ws.send(u8);
      } catch {}
    } else if (msg.type === "close") {
      if (ws) { try { ws.close(); } catch {} ws = null; }
    }
  });

  port.onDisconnect.addListener(() => {
    closed = true;
    if (ws) { try { ws.close(); } catch {} ws = null; }
  });
});
