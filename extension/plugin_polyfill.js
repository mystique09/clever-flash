// CleverFlash MV3 MAIN-world `document_start` Flash Plugin Polyfill
// Exposes Shockwave Flash 32.0 r0 in navigator.plugins & navigator.mimeTypes so
// sites using SWFObject, AC_FL_RunContent, or plugin detection emit their
// <object>/<embed> Flash elements instead of static "Get Flash" fallbacks.

(() => {
  if (window.__cleverFlashPluginPolyfill) return;
  window.__cleverFlashPluginPolyfill = true;

  try {
    const FLASH_NAME = "Shockwave Flash";
    const FLASH_DESC = "Shockwave Flash 32.0 r0";
    const FLASH_FILE = "cleverflash.js";
    const FLASH_VER = "32.0.0.465";
    const FLASH_MIME = "application/x-shockwave-flash";
    const SPLASH_MIME = "application/futuresplash";

    if (navigator.plugins && navigator.plugins[FLASH_NAME]) {
      return;
    }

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

    const origPlugins = Array.from(navigator.plugins || []);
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

    const origMimes = Array.from(navigator.mimeTypes || []);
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
      get: () => fakePlugins,
      configurable: true,
    });
    Object.defineProperty(navigator, "mimeTypes", {
      get: () => fakeMimes,
      configurable: true,
    });
  } catch {
    // Ignore restricted/sandboxed frames
  }
})();
