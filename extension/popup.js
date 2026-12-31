// CleverFlash MV3 Popup Controller

async function initPopup() {
  const chkEnabled = document.getElementById("chkEnabled");
  const chkHud = document.getElementById("chkHud");
  const chkDebug = document.getElementById("chkDebug");
  const embedCount = document.getElementById("embedCount");
  const txtProxy = document.getElementById("txtProxy");
  const proxyStatus = document.getElementById("proxyStatus");
  const btnLocalProxy = document.getElementById("btnLocalProxy");
  const btnPlayer = document.getElementById("btnPlayer");
  const btnReload = document.getElementById("btnReload");
  const saveNote = document.getElementById("saveNote");

  const updateProxyBadge = (val) => {
    if (!proxyStatus) return;
    proxyStatus.textContent = val ? "Active" : "Off";
    proxyStatus.style.color = val ? "#4ade80" : "#94a3b8";
  };

  const cfg = await chrome.storage.local.get(["enabled", "showHud", "debugLogs", "socketProxy"]);
  chkEnabled.checked = cfg.enabled !== false;
  if (chkHud) chkHud.checked = cfg.showHud !== false;
  if (chkDebug) chkDebug.checked = cfg.debugLogs === true;
  txtProxy.value = cfg.socketProxy || "";
  updateProxyBadge(txtProxy.value.trim());

  let activeTab = null;
  try {
    const tabs = await chrome.tabs.query({ active: true, currentWindow: true });
    if (tabs && tabs[0]) {
      activeTab = tabs[0];
      const st = await chrome.runtime.sendMessage({ type: "cfGetTabStatus", tabId: activeTab.id });
      if (st && typeof st.count === "number") {
        embedCount.textContent = String(st.count);
      }
    }
  } catch {}

  chkEnabled.addEventListener("change", async () => {
    await chrome.storage.local.set({ enabled: chkEnabled.checked });
    saveNote.textContent = "Saved. Reload tab to apply.";
  });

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
    if (activeTab && activeTab.id != null) {
      chrome.tabs.reload(activeTab.id);
      window.close();
    }
  });
}

initPopup();
