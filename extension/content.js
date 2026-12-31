// CleverFlash MV3 Content Script — Detects and replaces Flash <object>/<embed> elements

(() => {
  if (window.__cleverFlashContentInit) return;
  window.__cleverFlashContentInit = true;

  const FLASH_MIME = "application/x-shockwave-flash";
  const FLASH_CLSID = "clsid:d27cdb6e-ae6d-11cf-96b8-444553540000";
  const REPLACED_ATTR = "data-cleverflash-replaced";
  const hudEntries = [];
  let showHud = true;
  let replacedCount = 0;

  window.addEventListener("message", (ev) => {
    const d = ev.data;
    if (!d || d.type !== "cfHudStats") return;
    for (const entry of hudEntries) {
      if (entry.frame && entry.frame.contentWindow === ev.source) {
        if (entry.textEl) entry.textEl.textContent = String(d.text || "");
        break;
      }
    }
  });

  function syncHudVisibility() {
    for (const entry of hudEntries) {
      if (entry.hudEl && !entry.dismissed) {
        entry.hudEl.style.display = showHud ? "flex" : "none";
      }
    }
  }

  function looksLikeSwfUrl(u) {
    if (!u) return false;
    try {
      const parsed = new URL(u, document.baseURI);
      return /\.swf(\?|#|$)/i.test(parsed.pathname);
    } catch {
      return /\.swf(\?|#|$)/i.test(u);
    }
  }

  function resolveUrl(u, base) {
    if (!u) return "";
    try {
      const b = base ? new URL(base, document.baseURI).href : document.baseURI;
      return new URL(u, b).href;
    } catch {
      return u;
    }
  }

  function extractObjectInfo(el) {
    const tag = el.tagName.toLowerCase();
    if (tag === "embed") {
      const type = (el.getAttribute("type") || "").toLowerCase();
      const src = el.getAttribute("src") || "";
      if (type !== FLASH_MIME && !looksLikeSwfUrl(src)) return null;
      const base = el.getAttribute("base") || "";
      return {
        swfUrl: resolveUrl(src, base),
        baseUrl: base ? resolveUrl(base, "") : document.baseURI,
        flashvars: el.getAttribute("flashvars") || "",
        width: el.getAttribute("width") || "",
        height: el.getAttribute("height") || "",
      };
    }

    if (tag === "object") {
      const type = (el.getAttribute("type") || "").toLowerCase();
      const classid = (el.getAttribute("classid") || "").toLowerCase();
      const dataAttr = el.getAttribute("data") || "";
      const params = {};
      for (const p of el.querySelectorAll(":scope > param")) {
        const nm = (p.getAttribute("name") || "").toLowerCase();
        if (nm) params[nm] = p.getAttribute("value") || "";
      }
      const movieUrl = dataAttr || params.movie || params.src || "";
      const isFlash =
        type === FLASH_MIME ||
        classid === FLASH_CLSID ||
        looksLikeSwfUrl(movieUrl);
      if (!isFlash || !movieUrl) return null;
      const base = el.getAttribute("base") || params.base || "";
      return {
        swfUrl: resolveUrl(movieUrl, base),
        baseUrl: base ? resolveUrl(base, "") : document.baseURI,
        flashvars: el.getAttribute("flashvars") || params.flashvars || "",
        width: el.getAttribute("width") || "",
        height: el.getAttribute("height") || "",
      };
    }
    return null;
  }

  function replaceFlashElement(el, socketProxy) {
    if (!el || !el.parentNode || el.hasAttribute(REPLACED_ATTR)) return false;
    // Skip <embed> nested inside an already-matched <object>
    if (el.tagName.toLowerCase() === "embed" && el.closest("object")) {
      const parentObj = el.closest("object");
      if (extractObjectInfo(parentObj)) return false;
    }
    const info = extractObjectInfo(el);
    if (!info || !info.swfUrl) return false;

    el.setAttribute(REPLACED_ATTR, "1");

    const rect = el.getBoundingClientRect();
    const cssW = info.width
      ? (/^\d+$/.test(info.width) ? `${info.width}px` : info.width)
      : (rect.width > 0 ? `${Math.round(rect.width)}px` : "800px");
    const cssH = info.height
      ? (/^\d+$/.test(info.height) ? `${info.height}px` : info.height)
      : (rect.height > 0 ? `${Math.round(rect.height)}px` : "550px");

    const params = new URLSearchParams();
    params.set("embed", "1");
    params.set("swf", info.swfUrl);
    if (info.flashvars) params.set("flashvars", info.flashvars);
    if (info.baseUrl) params.set("base", info.baseUrl);
    if (socketProxy) params.set("socketProxy", socketProxy);

    const isPctH = /%$/.test(cssH);
    const wrap = document.createElement("div");
    wrap.className = "cleverflash-embed-wrap";
    wrap.style.display = "inline-flex";
    wrap.style.flexDirection = "column";
    wrap.style.alignItems = "stretch";
    wrap.style.verticalAlign = "top";
    wrap.style.width = cssW;
    if (isPctH) wrap.style.height = cssH;
    wrap.style.boxSizing = "border-box";
    wrap.style.background = "#0a0d16";

    const frame = document.createElement("iframe");
    frame.src = `${chrome.runtime.getURL("player.html")}#${params.toString()}`;
    frame.className = "cleverflash-embed-frame";
    frame.setAttribute("allow", "autoplay; fullscreen");
    frame.style.width = "100%";
    if (isPctH) {
      frame.style.flex = "1 1 auto";
      frame.style.minHeight = "0";
      frame.style.height = "100%";
    } else {
      frame.style.height = cssH;
    }
    frame.style.border = "0";
    frame.style.display = "block";
    frame.style.visibility = "visible";
    frame.style.background = "#0a0d16";
    if (el.id) frame.id = el.id;
    const elName = el.getAttribute("name");
    if (elName) frame.name = elName;

    const hudEl = document.createElement("div");
    hudEl.className = "cleverflash-hud";
    hudEl.style.display = showHud ? "flex" : "none";
    hudEl.style.alignItems = "center";
    hudEl.style.justifyContent = "space-between";
    hudEl.style.gap = "8px";
    hudEl.style.padding = "4px 10px";
    hudEl.style.background = "#0d1322";
    hudEl.style.borderTop = "1px solid #1e2942";
    hudEl.style.color = "#9ab1d4";
    hudEl.style.fontFamily = "ui-monospace, SFMono-Regular, Consolas, monospace";
    hudEl.style.fontSize = "11px";
    hudEl.style.lineHeight = "1.35";
    hudEl.style.boxSizing = "border-box";
    hudEl.style.userSelect = "none";
    hudEl.style.textAlign = "left";

    const textEl = document.createElement("span");
    textEl.style.overflow = "hidden";
    textEl.style.textOverflow = "ellipsis";
    textEl.style.whiteSpace = "nowrap";
    textEl.style.flex = "1 1 auto";
    textEl.textContent = "CleverFlash · Initializing WebAssembly...";

    const closeBtn = document.createElement("button");
    closeBtn.type = "button";
    closeBtn.textContent = "×";
    closeBtn.title = "Hide stats bar";
    closeBtn.style.background = "transparent";
    closeBtn.style.border = "0";
    closeBtn.style.color = "#64748b";
    closeBtn.style.cursor = "pointer";
    closeBtn.style.fontSize = "14px";
    closeBtn.style.lineHeight = "1";
    closeBtn.style.padding = "0 2px";
    closeBtn.style.flex = "0 0 auto";

    const entry = { frame, hudEl, textEl, dismissed: false };
    closeBtn.addEventListener("click", () => {
      entry.dismissed = true;
      hudEl.style.display = "none";
    });

    hudEl.appendChild(textEl);
    hudEl.appendChild(closeBtn);
    wrap.appendChild(frame);
    wrap.appendChild(hudEl);
    hudEntries.push(entry);

    el.replaceWith(wrap);
    replacedCount++;
    return true;
  }

  function scanTree(root, socketProxy) {
    let added = 0;
    const nodes = [];
    if (root instanceof Element && (root.tagName === "OBJECT" || root.tagName === "EMBED")) {
      nodes.push(root);
    }
    if (root && typeof root.querySelectorAll === "function") {
      for (const el of root.querySelectorAll("object, embed")) {
        nodes.push(el);
      }
    }
    for (const el of nodes) {
      if (replaceFlashElement(el, socketProxy)) added++;
    }
    if (added > 0) {
      chrome.runtime.sendMessage({ type: "cfReportEmbeds", count: added, reset: false }).catch(() => {});
    }
  }

  chrome.storage.local.get(["enabled", "showHud", "socketProxy"]).then((cfg) => {
    const enabled = cfg.enabled !== false;
    showHud = cfg.showHud !== false;
    if (!enabled) return;

    if (chrome.storage && chrome.storage.onChanged) {
      chrome.storage.onChanged.addListener((changes, area) => {
        if (area === "local" && changes.showHud) {
          showHud = changes.showHud.newValue !== false;
          for (const entry of hudEntries) entry.dismissed = false;
          syncHudVisibility();
        }
      });
    }

    const socketProxy = String(cfg.socketProxy || "").trim();
    scanTree(document, socketProxy);
    window.addEventListener("load", () => scanTree(document, socketProxy), { once: true });

    const obs = new MutationObserver((mutations) => {
      for (const m of mutations) {
        if (m.target && m.target.nodeType === Node.ELEMENT_NODE) {
          if (m.type === "attributes" || m.target.tagName === "OBJECT") {
            scanTree(m.target, socketProxy);
          }
        }
        for (const node of m.addedNodes) {
          if (node.nodeType === Node.ELEMENT_NODE) {
            scanTree(node, socketProxy);
          }
        }
      }
    });
    if (document.documentElement) {
      obs.observe(document.documentElement, {
        childList: true,
        subtree: true,
        attributes: true,
        attributeFilter: ["data", "src", "type"],
      });
    }
  }).catch(() => {});
})();
