# CleverFlash + Electrobun Example

A standalone desktop app template wrapping **CleverFlash WebAssembly** inside **[Electrobun](https://electrobun.dev/)** with an **in-process Bun WebSocket ↔ raw TCP bridge** and **CORS-free SWF HTTP proxy**.

Because Electrobun's main process runs directly on **Bun**, there is **no separate sidecar executable and no terminal window to open**:
- `Bun.serve` listens on an ephemeral loopback port (`127.0.0.1:<random>`) and shuts down automatically when the app window closes.
- Flash `Socket` / `XMLSocket` calls from CleverFlash WASM tunnel over `ws://127.0.0.1:<port>/ws?host=...&port=...` → Bun's native `Bun.connect(...)` raw TCP sockets (enforcing an explicit `allowedTcpHosts` allowlist — never an open proxy).
- Flash `URLLoader` / `Loader` HTTP(S) calls route through `/proxy?url=...` with an in-process cookie jar so cross-origin remote `.swf` files, APIs, and login `POST`s work seamlessly inside the native OS WebView (WebView2 on Windows, WKWebView on macOS, WebKitGTK on Linux).

## Architecture

```text
Electrobun BrowserWindow (Native WebView + WebGPU/WebGL2 + Web Audio)
  │  Loads http://127.0.0.1:<ephemeral>/
  │  Runs CleverFlash WASM (clever_flash.wasm + webgpu_renderer.mjs / webgl2_renderer.mjs + app.mjs)
  │
  ├──▶ HTTP GET/POST /proxy?url=... ──▶ Bun fetch() + in-memory Cookie Jar (no CORS errors)
  └──▶ WS /ws?host=H&port=P         ──▶ Allowlist check ──▶ Bun.connect(H, P) (raw TCP)
```

## Quick Start

### Prerequisites
- [Bun](https://bun.sh/) (`>= 1.2`)

### 1. Install & Run in Dev Mode

```bash
cd examples/electrobun
bun install
bun run dev
```

On first run, Electrobun 2.x (via Hutch) automatically materializes its local `.hutch/devkit` SDK types (you can also run `bun run prepare:sdk` explicitly for editor IntelliSense before starting). `bun run sync` runs automatically before `dev`/`build`:
- Inside this repository, it copies `dist/clever_flash.wasm`, `web/app.mjs`, `web/webgpu_renderer.mjs`, `web/webgl2_renderer.mjs`, and `assets/logo.png` into `assets/runtime/`.
- If you copy `examples/electrobun/` out into your own repository, `bun run sync` automatically downloads the latest `CleverFlash-web-wasm.zip` from GitHub Releases.

### 2. Wrap Any Remote SWF / Online Flash App

Edit [`app.config.json`](app.config.json):

```json
{
  "windowTitle": "My Flash App",
  "width": 960,
  "height": 600,
  "swfUrl": "https://example.com/game/loader.swf",
  "baseUrl": "https://example.com/game/",
  "flashvars": "",
  "allowedTcpHosts": [
    "*.example.com:5588"
  ],
  "showToolbar": false,
  "showHud": true,
  "debugLogs": false
}
```

Or override at launch time via environment variables without editing JSON:

```bash
CF_SWF_URL="https://example.com/game/loader.swf" \
CF_ALLOW_TCP="*.example.com:5588" \
bun run dev
```

### 3. Build a Distributable Desktop App

```bash
bun run build:release
```

### 4. Browser-Only Preview & Tests

You can also run the exact same Bun HTTP proxy + WebSocket-to-TCP bridge server in a regular browser or run the unit/integration tests:

```bash
# Serve at http://127.0.0.1:9345/
bun run serve:web

# Run allowlist + live WebSocket <-> TCP echo tests
bun test
```

## Security Notes

- The local bridge binds strictly to `127.0.0.1` on an ephemeral port and tears down on window close.
- `allowedTcpHosts` requires explicit `host:port`, `host:*`, or `*.domain.com:port` rules; unrestricted open-proxy patterns (`*:*`, `*:port`) are rejected.
- `/proxy` permits only `http://` and `https://` targets and blocks self-recursion.
