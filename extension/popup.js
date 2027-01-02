// CleverFlash MV3 Popup Controller

async function initPopup() {
  const subVersion = document.getElementById("subVersion");
  const chkEnabled = document.getElementById("chkEnabled");
  const siteRow = document.getElementById("siteRow");
  const lblSiteEnabled = document.getElementById("lblSiteEnabled");
  const chkSiteEnabled = document.getElementById("chkSiteEnabled");
  const chkHud = document.getElementById("chkHud");
  const chkDebug = document.getElementById("chkDebug");
  const embedCount = document.getElementById("embedCount");
  const txtProxy = document.getElementById("txtProxy");
  const proxyStatus = document.getElementById("proxyStatus");
  const btnLocalProxy = document.getElementById("btnLocalProxy");
  const btnPlayer = document.getElementById("btnPlayer");
  const btnReload = document.getElementById("btnReload");
  const saveNote = document.getElementById("saveNote");

  if (subVersion && chrome.runtime && typeof chrome.runtime.getManifest === "function") {
    try {
      const m = chrome.runtime.getManifest();
      if (m && m.version) subVersion.textContent = `v${m.version} · Pure-CleverLang + WASM`;
    } catch {}
  }

  const updateProxyBadge = (val) => {
    if (!proxyStatus) return;
    proxyStatus.textContent = val ? "Active" : "Off";
    proxyStatus.style.color = val ? "#4ade80" : "#94a3b8";
  };

  const cfg = await chrome.storage.local.get(["enabled", "disabledHosts", "showHud", "debugLogs", "socketProxy"]);
  chkEnabled.checked = cfg.enabled !== false;
  let disabledHosts = Array.isArray(cfg.disabledHosts)
    ? cfg.disabledHosts.map((h) => String(h || "").trim().toLowerCase()).filter(Boolean)
    : [];
  if (chkHud) chkHud.checked = cfg.showHud !== false;
  if (chkDebug) chkDebug.checked = cfg.debugLogs === true;
  txtProxy.value = cfg.socketProxy || "";
  updateProxyBadge(txtProxy.value.trim());

  let activeTab = null;
  let activeHost = "";
  try {
    const tabs = await chrome.tabs.query({ active: true, currentWindow: true });
    if (tabs && tabs[0]) {
      activeTab = tabs[0];
      if (activeTab.url && /^https?:\/\//i.test(activeTab.url)) {
        try {
          activeHost = new URL(activeTab.url).hostname.toLowerCase();
        } catch {}
      }
      const st = await chrome.runtime.sendMessage({ type: "cfGetTabStatus", tabId: activeTab.id });
      if (st && typeof st.count === "number") {
        embedCount.textContent = String(st.count);
      }
    }
  } catch {}

  const syncSiteToggleUi = () => {
    if (!siteRow || !chkSiteEnabled || !lblSiteEnabled) return;
    if (!activeHost) {
      siteRow.style.display = "none";
      return;
    }
    siteRow.style.display = "flex";
    lblSiteEnabled.textContent = `Enable on ${activeHost}`;
    lblSiteEnabled.title = activeHost;
    chkSiteEnabled.checked = !disabledHosts.includes(activeHost);
    chkSiteEnabled.disabled = !chkEnabled.checked;
  };
  syncSiteToggleUi();

  const syncPolyfillNow = async () => {
    try {
      await chrome.runtime.sendMessage({ type: "cfSyncPolyfill" });
    } catch {}
  };

  chkEnabled.addEventListener("change", async () => {
    await chrome.storage.local.set({ enabled: chkEnabled.checked });
    syncSiteToggleUi();
    await syncPolyfillNow();
    saveNote.textContent = "Saved. Reload tab to apply.";
  });

  if (chkSiteEnabled) {
    chkSiteEnabled.addEventListener("change", async () => {
      if (!activeHost) return;
      const next = new Set(disabledHosts);
      if (chkSiteEnabled.checked) {
        next.delete(activeHost);
      } else {
        next.add(activeHost);
      }
      disabledHosts = Array.from(next);
      await chrome.storage.local.set({ disabledHosts });
      await syncPolyfillNow();
      saveNote.textContent = chkSiteEnabled.checked
        ? `Enabled on ${activeHost}. Reload tab to apply.`
        : `Disabled on ${activeHost}. Reload tab to apply.`;
    });
  }

  if (chkHud) {
    chkHud.addEventListener("change", async () => {
      await chrome.storage.local.set({ showHud: chkHud.checked });
      saveNote.textContent = chkHud.checked ? "Stats bar enabled." : "Stats bar hidden.";
    });
  }

  if (chkDebug) {
    chkDebug.addEventListener("change", async () => {
      await chrome.storage.local.set({ debugLogs: chkDebug.checked });
      saveNote.textContent = chkDebug.checked ? "Debug logs enabled." : "Debug logs muted.";
    });
  }

  const saveProxyNow = async () => {
    const val = txtProxy.value.trim();
    updateProxyBadge(val);
    await chrome.storage.local.set({ socketProxy: val });
    saveNote.textContent = val ? `Proxy saved: ${val}` : "Proxy cleared.";
  };

  txtProxy.addEventListener("input", () => { void saveProxyNow(); });
  txtProxy.addEventListener("change", () => { void saveProxyNow(); });
  if (btnLocalProxy) {
    btnLocalProxy.addEventListener("click", async () => {
      txtProxy.value = "ws://127.0.0.1:9340";
      await saveProxyNow();
    });
  }

  btnPlayer.addEventListener("click", async () => {
    await saveProxyNow();
    chrome.tabs.create({ url: chrome.runtime.getURL("player.html") });
  });

  btnReload.addEventListener("click", async () => {
    await saveProxyNow();
    await syncPolyfillNow();
    if (activeTab && activeTab.id != null) {
      chrome.tabs.reload(activeTab.id);
      window.close();
    }
  });
}

initPopup();
