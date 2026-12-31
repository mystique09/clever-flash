// CleverFlash MV3 Content Script — Detects and replaces Flash <object>/<embed> elements

(() => {
  if (window.__cleverFlashContentInit) return;
  window.__cleverFlashContentInit = true;

  const FLASH_MIME = "application/x-shockwave-flash";
  const FLASH_CLSID = "clsid:d27cdb6e-ae6d-11cf-96b8-444553540000";
  const REPLACED_ATTR = "data-cleverflash-replaced";
  let replacedCount = 0;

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

    const frame = document.createElement("iframe");
    frame.src = `${chrome.runtime.getURL("player.html")}#${params.toString()}`;
    frame.className = "cleverflash-embed-frame";
    frame.setAttribute("allow", "autoplay; fullscreen");
    frame.setAttribute("allowfullscreen", "true");
    frame.style.width = cssW;
    frame.style.height = cssH;
    frame.style.border = "0";
    frame.style.display = "inline-block";
    frame.style.visibility = "visible";
    frame.style.background = "#0a0d16";
    frame.style.verticalAlign = "top";
    if (el.id) frame.id = el.id;
    const elName = el.getAttribute("name");
    if (elName) frame.name = elName;

    el.replaceWith(frame);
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

  chrome.storage.local.get(["enabled", "disabledHosts", "socketProxy"]).then((cfg) => {
    const enabled = cfg.enabled !== false;
    const host = window.location.hostname || "";
    const disabledHosts = cfg.disabledHosts || {};
    if (!enabled || (host && disabledHosts[host])) return;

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
