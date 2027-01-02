// CleverFlash MV3 MAIN-world `document_start` Flash Plugin Polyfill & ExternalInterface Bridge
// 1. Dynamically exposes Shockwave Flash 32.0 r0 (`filename: "cleverflash.js"`) in
//    navigator.plugins & navigator.mimeTypes unless the page opts out or self-hosts CleverFlash.
// 2. Bridges two-way ExternalInterface (`call` + `addCallback`) across the cross-origin
//    chrome-extension:// embed iframe boundary via verified per-embed channel tokens.

(() => {
  const FLASH_NAME = "Shockwave Flash";
  const FLASH_DESC = "Shockwave Flash 32.0 r0";
  const FLASH_FILE = "cleverflash.js";
  const FLASH_VER = "32.0.0.465";
  const FLASH_MIME = "application/x-shockwave-flash";
  const SPLASH_MIME = "application/futuresplash";

  function isSelfHostedActive() {
    try {
      if (window.CleverFlashRuntime) return true;
      const root = document.documentElement;
      if (root && root.hasAttribute("data-cleverflash-selfhosted")) return true;
      if (document.querySelector && document.querySelector("[data-cleverflash-selfhosted]")) return true;
    } catch {}
    return false;
  }

  function isPageOptedOut() {
    try {
      const root = document.documentElement;
      if (root && root.hasAttribute("data-cleverflash-disable")) return true;
      if (isSelfHostedActive()) return true;
      const metas = document.querySelectorAll
        ? document.querySelectorAll('meta[name="cleverflash-extension" i]')
        : [];
      for (let i = 0; i < metas.length; i++) {
        const val = String(metas[i].getAttribute("content") || "").trim().toLowerCase();
        if (val === "disable" || val === "disabled" || val === "false" || val === "off") {
          return true;
        }
      }
    } catch {}
    return false;
  }

  // Allow the isolated-world content script to query MAIN-world `window.CleverFlashRuntime`
  // synchronously via a custom DOM event.
  if (!window.__cleverFlashSelfHostProbeInstalled) {
    window.__cleverFlashSelfHostProbeInstalled = true;
    try {
      document.addEventListener("__cfCheckSelfHosted", () => {
        if (isSelfHostedActive() && document.documentElement) {
          document.documentElement.setAttribute("data-cleverflash-selfhosted", "1");
        }
      });
    } catch {}
  }

  // ---- 1. Dynamic Flash Plugin Polyfill ----
  if (!window.__cleverFlashPluginPolyfill) {
    window.__cleverFlashPluginPolyfill = true;

    try {
      const origPluginsObj = navigator.plugins;
      const origMimesObj = navigator.mimeTypes;

      if (!(origPluginsObj && origPluginsObj[FLASH_NAME])) {
        const flashMime = Object.create(typeof MimeType === "function" ? MimeType.prototype : Object.prototype);
        const splashMime = Object.create(typeof MimeType === "function" ? MimeType.prototype : Object.prototype);
        const flashPlugin = Object.create(typeof Plugin === "function" ? Plugin.prototype : Object.prototype);

        Object.defineProperties(flashMime, {
          type: { value: FLASH_MIME, enumerable: true },
          suffixes: { value: "swf", enumerable: true },
          description: { value: FLASH_NAME, enumerable: true },
          enabledPlugin: { value: flashPlugin, enumerable: true },
        });

        Object.defineProperties(splashMime, {
          type: { value: SPLASH_MIME, enumerable: true },
          suffixes: { value: "spl", enumerable: true },
          description: { value: "FutureSplash Player", enumerable: true },
          enabledPlugin: { value: flashPlugin, enumerable: true },
        });

        const pluginMimes = [flashMime, splashMime];
        Object.defineProperties(flashPlugin, {
          name: { value: FLASH_NAME, enumerable: true },
          description: { value: FLASH_DESC, enumerable: true },
          filename: { value: FLASH_FILE, enumerable: true },
          version: { value: FLASH_VER, enumerable: true },
          length: { value: pluginMimes.length, enumerable: true },
          0: { value: flashMime, enumerable: true },
          1: { value: splashMime, enumerable: true },
          [FLASH_MIME]: { value: flashMime, enumerable: false },
          [SPLASH_MIME]: { value: splashMime, enumerable: false },
          item: {
            value: function item(index) { return pluginMimes[index] || null; },
            enumerable: false,
          },
          namedItem: {
            value: function namedItem(name) {
              return pluginMimes.find((m) => m.type === name) || null;
            },
            enumerable: false,
          },
          [Symbol.iterator]: {
            value: function* () { yield* pluginMimes; },
            enumerable: false,
          },
        });

        const origPlugins = Array.from(origPluginsObj || []);
        const allPlugins = [...origPlugins, flashPlugin];
        const fakePlugins = Object.create(typeof PluginArray === "function" ? PluginArray.prototype : Object.prototype);

        allPlugins.forEach((p, idx) => {
          Object.defineProperty(fakePlugins, idx, { value: p, enumerable: true });
          if (p && p.name && !(p.name in fakePlugins)) {
            Object.defineProperty(fakePlugins, p.name, { value: p, enumerable: false });
          }
        });
        Object.defineProperties(fakePlugins, {
          length: { value: allPlugins.length, enumerable: true },
          item: {
            value: function item(index) { return allPlugins[index] || null; },
            enumerable: false,
          },
          namedItem: {
            value: function namedItem(name) {
              return allPlugins.find((p) => p && p.name === name) || null;
            },
            enumerable: false,
          },
          refresh: {
            value: function refresh() {},
            enumerable: false,
          },
          [Symbol.iterator]: {
            value: function* () { yield* allPlugins; },
            enumerable: false,
          },
        });

        const origMimes = Array.from(origMimesObj || []);
        const allMimes = [...origMimes];
        if (!allMimes.some((m) => m && m.type === FLASH_MIME)) allMimes.push(flashMime);
        if (!allMimes.some((m) => m && m.type === SPLASH_MIME)) allMimes.push(splashMime);
        const fakeMimes = Object.create(typeof MimeTypeArray === "function" ? MimeTypeArray.prototype : Object.prototype);

        allMimes.forEach((m, idx) => {
          Object.defineProperty(fakeMimes, idx, { value: m, enumerable: true });
          if (m && m.type && !(m.type in fakeMimes)) {
            Object.defineProperty(fakeMimes, m.type, { value: m, enumerable: false });
          }
        });
        Object.defineProperties(fakeMimes, {
          length: { value: allMimes.length, enumerable: true },
          item: {
            value: function item(index) { return allMimes[index] || null; },
            enumerable: false,
          },
          namedItem: {
            value: function namedItem(type) {
              return allMimes.find((m) => m && m.type === type) || null;
            },
            enumerable: false,
          },
          [Symbol.iterator]: {
            value: function* () { yield* allMimes; },
            enumerable: false,
          },
        });

        Object.defineProperty(navigator, "plugins", {
          get: () => (isPageOptedOut() ? origPluginsObj : fakePlugins),
          configurable: true,
        });
        Object.defineProperty(navigator, "mimeTypes", {
          get: () => (isPageOptedOut() ? origMimesObj : fakeMimes),
          configurable: true,
        });
      }
    } catch {
      // Ignore restricted/sandboxed frames
    }
  }

  // ---- 2. Verified Two-Way ExternalInterface Bridge (Host Page <-> Extension Iframe) ----
  if (!window.__cleverFlashEiBridgeInstalled) {
    window.__cleverFlashEiBridgeInstalled = true;

    const FORBIDDEN_PROPS = new Set(["__proto__", "constructor", "prototype"]);

    function findVerifiedEmbedFrame(ev, channel) {
      if (!channel || typeof channel !== "string" || !ev || !ev.source) return null;
      const frames = document.querySelectorAll("iframe.cleverflash-embed-frame");
      for (let i = 0; i < frames.length; i++) {
        const frame = frames[i];
        if (
          frame.dataset &&
          frame.dataset.cfEiChannel === channel &&
          frame.contentWindow === ev.source
        ) {
          try {
            const expectedOrigin = new URL(frame.src, document.baseURI).origin;
            if (expectedOrigin && expectedOrigin !== "null" && ev.origin !== expectedOrigin) {
              return null;
            }
          } catch {}
          return frame;
        }
      }
      return null;
    }

    function resolveHostCallable(path) {
      if (!path || typeof path !== "string") return null;
      if (typeof window[path] === "function") {
        return { fn: window[path], thisArg: window };
      }
      const parts = path.split(".");
      let parent = window;
      let cur = window;
      for (let i = 0; i < parts.length; i++) {
        const seg = parts[i];
        if (cur == null || !seg || FORBIDDEN_PROPS.has(seg)) return null;
        parent = cur;
        cur = cur[seg];
      }
      return typeof cur === "function" ? { fn: cur, thisArg: parent } : null;
    }

    function serializeExtValue(val) {
      if (val === undefined || val === null) return "";
      if (typeof val === "string") return val;
      try {
        const json = JSON.stringify(val);
        return json === undefined ? "" : json;
      } catch {
        try { return String(val); } catch { return ""; }
      }
    }

    function sanitizePostArgs(args) {
      try {
        return JSON.parse(JSON.stringify(args));
      } catch {
        return args.map((a) => (a === undefined || a === null ? null : String(a)));
      }
    }

    window.addEventListener("message", (ev) => {
      const d = ev && ev.data;
      if (!d || typeof d !== "object") return;
      if (d.type !== "cfExtCall" && d.type !== "cfExtRegister") return;

      const channel = d.channel;
      const frame = findVerifiedEmbedFrame(ev, channel);
      if (!frame) return;

      const targetOrigin = (ev.origin && ev.origin !== "null") ? ev.origin : "*";

      if (d.type === "cfExtRegister") {
        const fnName = typeof d.fnName === "string" ? d.fnName.trim() : "";
        if (!fnName || FORBIDDEN_PROPS.has(fnName)) return;
        frame[fnName] = function () {
          const args = Array.prototype.slice.call(arguments);
          if (!frame.contentWindow) return;
          try {
            frame.contentWindow.postMessage(
              { type: "cfExtInvoke", channel, fnName, args },
              targetOrigin
            );
          } catch {
            try {
              frame.contentWindow.postMessage(
                { type: "cfExtInvoke", channel, fnName, args: sanitizePostArgs(args) },
                targetOrigin
              );
            } catch {}
          }
        };
        return;
      }

      // d.type === "cfExtCall"
      const reqId = Number(d.reqId) >>> 0;
      const reply = (ok, resultStr) => {
        try {
          ev.source.postMessage(
            {
              type: "cfExtResult",
              channel,
              reqId,
              ok: ok ? 1 : 0,
              resultStr: typeof resultStr === "string" ? resultStr : "",
            },
            targetOrigin
          );
        } catch {}
      };

      const resolved = resolveHostCallable(d.fnName);
      if (!resolved) {
        reply(false, "");
        return;
      }

      try {
        const callArgs = Array.isArray(d.args) ? d.args : [];
        const ret = resolved.fn.apply(resolved.thisArg, callArgs);
        if (ret && (typeof ret === "object" || typeof ret === "function") && typeof ret.then === "function") {
          ret.then(
            (val) => reply(true, serializeExtValue(val)),
            () => reply(false, "")
          );
        } else {
          reply(true, serializeExtValue(ret));
        }
      } catch {
        reply(false, "");
      }
    });
  }
})();
