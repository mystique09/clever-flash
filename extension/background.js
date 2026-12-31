// CleverFlash MV3 Background Service Worker

const DEFAULT_SETTINGS = {
  enabled: true,
  socketProxy: "",
  disabledHosts: {},
};

const tabEmbedCounts = new Map();

chrome.runtime.onInstalled.addListener(async () => {
  const cur = await chrome.storage.local.get(Object.keys(DEFAULT_SETTINGS));
  const next = {};
  for (const [k, v] of Object.entries(DEFAULT_SETTINGS)) {
    if (cur[k] === undefined) next[k] = v;
  }
  if (Object.keys(next).length > 0) {
    await chrome.storage.local.set(next);
  }
});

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
