// CleverFlash MV3 Popup Controller

async function initPopup() {
  const chkEnabled = document.getElementById("chkEnabled");
  const siteRow = document.getElementById("siteRow");
  const siteLabel = document.getElementById("siteLabel");
  const chkSite = document.getElementById("chkSite");
  const embedCount = document.getElementById("embedCount");
  const txtProxy = document.getElementById("txtProxy");
  const btnPlayer = document.getElementById("btnPlayer");
  const btnReload = document.getElementById("btnReload");
  const saveNote = document.getElementById("saveNote");

  const cfg = await chrome.storage.local.get(["enabled", "disabledHosts", "socketProxy"]);
  const disabledHosts = { ...(cfg.disabledHosts || {}) };
  chkEnabled.checked = cfg.enabled !== false;
  txtProxy.value = cfg.socketProxy || "";

  let activeTab = null;
  let activeHost = "";
  try {
    const tabs = await chrome.tabs.query({ active: true, currentWindow: true });
    if (tabs && tabs[0]) {
      activeTab = tabs[0];
      if (activeTab.url && /^https?:/i.test(activeTab.url)) {
        activeHost = new URL(activeTab.url).hostname;
        siteRow.style.display = "flex";
        siteLabel.textContent = `Enable on ${activeHost}`;
        chkSite.checked = !disabledHosts[activeHost];
      }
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

  chkSite.addEventListener("change", async () => {
    if (!activeHost) return;
    if (chkSite.checked) delete disabledHosts[activeHost];
    else disabledHosts[activeHost] = true;
    await chrome.storage.local.set({ disabledHosts });
    saveNote.textContent = "Site override saved. Reload tab to apply.";
  });

  let proxyTimer = null;
  txtProxy.addEventListener("input", () => {
    clearTimeout(proxyTimer);
    proxyTimer = setTimeout(async () => {
      await chrome.storage.local.set({ socketProxy: txtProxy.value.trim() });
      saveNote.textContent = "Proxy setting saved.";
    }, 300);
  });

  btnPlayer.addEventListener("click", () => {
    chrome.tabs.create({ url: chrome.runtime.getURL("player.html") });
  });

  btnReload.addEventListener("click", () => {
    if (activeTab && activeTab.id != null) {
      chrome.tabs.reload(activeTab.id);
      window.close();
    }
  });
}

initPopup();
