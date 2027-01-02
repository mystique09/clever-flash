<p align="center">
  <img src="assets/logo.png" alt="CleverFlash Logo" width="128" height="128" />
</p>

<h1 align="center">CleverFlash</h1>

<p align="center">
  <strong>A clean-slate, formally verified Adobe Flash (SWF) emulator written in 100% pure CleverLang</strong>
</p>

<p align="center">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-blue.svg" alt="MIT License" /></a>
  <img src="https://img.shields.io/badge/status-WIP%20%7C%20experimental-orange.svg" alt="Status: WIP | Experimental" />
  <img src="https://img.shields.io/badge/purity-0%20unsafe%20%7C%200%20extern-brightgreen.svg" alt="0 unsafe | 0 extern" />
  <img src="https://img.shields.io/badge/BV%20proofs-142%2F142%20proven-38bdf8.svg" alt="142/142 BV proofs" />
  <img src="https://img.shields.io/badge/platforms-Windows%20%7C%20Linux%20%7C%20macOS%20%7C%20WASM%20%7C%20Chrome-f59e0b.svg" alt="Platforms" />
</p>

> [!WARNING]
> **Experimental / Work in Progress:** CleverFlash is under active development and should be considered **experimental**. While many real-world AVM1 and AVM2 SWFs already run interactively, you may encounter rendering quirks, missing ActionScript edge cases, audio glitches, or breaking CLI/host ABI changes between commits.

> [!NOTE]
> **Notice:** CleverFlash is an independent, clean-slate open-source Flash (SWF) runtime written in pure CleverLang. It is not affiliated with or endorsed by Adobe Inc. Use at your own risk and always back up local `.sol` save files before testing experimental builds.

---

## Demo

<p align="center">
  <a href="assets/demo.mp4">
    <img src="assets/demo.webp" alt="CleverFlash live emulator demo" width="760" />
  </a>
</p>

<p align="center">
  <em>Running complex real-world multi-SWF ActionScript 3 content natively in CleverFlash Desktop (Direct3D 11 + 4x MSAA Loop-Blinn). <a href="assets/demo.mp4">Watch full 30 FPS MP4 recording</a>.</em>
</p>

---

**CleverFlash** is a clean-slate, high-performance **Adobe Flash (SWF) emulator** supporting both **AVM1 (ActionScript 1/2)** and **AVM2 (ActionScript 3)**, pure-CleverLang **MP3 / AAC / Nellymoser / Speex / ADPCM audio**, **GPU pixel filters & blend modes**, **live networking / AMF0+AMF3 / persistent `.sol` SharedObjects**, **multi-SWF `Loader`**, **9-slice scaling**, **interactive `TextField`**, **Stage3D AGAL transpilation**, and an **AVM2 ABC → WebAssembly 1.0 JIT**.

The entire emulator core is written in **100% pure CleverLang** (`0 unsafe`, `0 extern`, `caps = []`), compiling from a single codebase to:
- **Native Desktop** — Windows (Direct3D 11 + `winmm` + async `WinHTTP` + `WinSock2`), Linux (OpenGL 3.3 Core + X11/GLX + POSIX sockets), and macOS (OpenGL 3.3 Core + Cocoa + POSIX sockets)
- **WebAssembly + WebGL2** — zero-import `wasm32-freestanding` browser player with Web Audio & `fetch`/`WebSocket` I/O
- **Chrome Extension (MV3)** — drop-in browser extension that automatically detects and replaces `<object>` / `<embed>` Flash embeds on web pages, plus a standalone `.swf` player tab

## Highlights

- **100% Pure CleverLang Core (`0 unsafe`, `0 extern`, `caps = []`):** Verified in CI on every PR with `clever check`, `clever prove --strict`, and randomized property tests.
- **Zero CPU Triangulation — 4× MSAA Loop-Blinn + Stencil-Then-Cover + 9-Slice:** Flash's dual-fill quadratic Bézier edges, `DefineMorphShape1/2`, `DefineScalingGrid` (9-slice scaling preserving crisp 1:1 rounded corners), and `DefineFont1..3` vector glyphs compile straight into hardware Loop-Blinn curve triangles (`u² - v < 0`) evaluated per-sample, with a formally verified 8-bit hardware stencil protocol for cutout holes, `DisplayObject.mask`, `DisplayObject.scrollRect`, and 126-level nested `clipDepth` masks.
- **Exact Vector Hit-Testing & Geometry:** Exact Loop-Blinn fill (even-odd / non-zero) and stroke triangle hit-testing for `Graphics`, `DefineShape*`, `DefineButton*`, and `DisplayObject.hitTestPoint(..., shapeFlag = true)`, paired with live `Transform.concatenatedMatrix` / `concatenatedColorTransform` and persistent `BitmapData.draw` SWF caches.
- **Pure-CleverLang Audio & Embedded Video (`src/media/`):** MPEG-1/2/2.5 Layer III **MP3**, **Nellymoser Asao**, **Speex Wideband**, **AAC-LC**, 2/3/4/5-bit IMA-ADPCM, 8/16-bit PCM, 32-channel 44.1 kHz stereo mixing + 512-pt radix-2 FFT `SoundMixer.computeSpectrum`, plus **Sorenson Spark H.263**, **On2 VP6/VP6A**, **Screen Video v1/v2**, **H.264/AVC Baseline**, and **FLV** demuxing.
- **Live Networking, AMF0/AMF3, `.sol` LSO & Multi-SWF `Loader` (`src/net/`, `src/runtime/`):** Pure-data bidirectional `CFIO` v1 protocol powering `URLLoader`, `URLStream`, `Socket`, `XMLSocket`, `NetConnection` AMF0/AMF3 RPC + `Responder`, persistent Adobe `"TCSO"` `.sol` `SharedObject`, `ExternalInterface`, `LoadVars`, and `MovieClipLoader`, paired with a 4,096-slot / 512 MiB multi-SWF `ChildSwfSlot` registry and collision-free GPU resource ID pools.
- **Scissored GPU Pixel Filters (`CFGR` v3) & All 14 Flash BlendModes:** Lossless `PlaceObject3`/`PlaceObject4` `FILTERLIST` + AS2/AS3 container & leaf `filters` covering DropShadow, Blur, Glow, Bevel, 4×5 ColorMatrix, N×M Convolution, DisplacementMap, GradientGlow, and GradientBevel via scissored dirty-rect offscreen passes, plus all 14 Flash `BlendMode`s.
- **Full AVM1 & AVM2 VMs + Monomorphic ICs + Stage3D AGAL + ABC → WASM 1.0 JIT:**
  - **SWF & AVM1:** All **70/70** SWF container tags, **100/100** Flash 3–8 opcodes, Top-Level built-ins, and **64/64** AS1/AS2 classes.
  - **AVM2:** Lazy zero-copy ABC **46.16 + 47.16** parser, pre-decoded flat instruction slabs with **Monomorphic Inline Caches (`icTable`)**, all **168/168** AVM2 opcodes, **33/33 packages (`455/455` types + `54/54` package functions)**, **42-opcode Stage3D AGAL v1/v2 → HLSL 5.0 + GLSL 3.30/ES 3.00** transpiler, and an **AVM2 ABC → WebAssembly 1.0 JIT**.
- **142 Machine-Checked SAT/LRAT Formal Safety Laws (`src/proofs/laws.clvr`):** `142/142` proven & manifest-verified by CleverLang's proof kernel (`220/220` randomized property tests passing) covering SWF sign-extension, CXFORM, handles, NaN-boxing, LRU budgets, 8-bit stencil/`clipDepth`, LZMA1, ActionScript shifts, ABC `u30`/`s24`, morph lerp, ADPCM/mixer, AGAL bitfields, WASM LEB128, GPU filter stack/BlendMode/RegExp/XML, MP3 frame sizes, AMF0/AMF3 `U29` & `CFIO`, 9-slice monotonicity, and `TextField` caret/selection invariants.

## Architecture Overview

```text
SWF (FWS / CWS / ZWS LZMA) + Child SWFs (Loader / loadBytes / loadMovie)
  │
  ▼
src/swf/ (Zero-copy parser + 30-slot O(1) CFSW v4 + DefineScalingGrid 9-Slice)
  ├──▶ src/media/   (MP3, AAC, Nellymoser, Speex, IMA-ADPCM, PCM, 32-ch mixer, Video/FLV)
  ├──▶ src/net/     (AMF0/AMF3 codec, Adobe .sol LSO, bidirectional CFIO v1 Host I/O)
  ├──▶ src/vm/      (Flat-arena GC heap, Loop-Blinn Graphics, BitmapData, Geom3D, TextField+CSS, E4X XML, NFA RegExp)
  ├──▶ src/avm1/    (100 opcodes, 64 built-in classes, Button/Clip actions)
  ├──▶ src/avm2/    (Lazy ABC 46.16/47.16, 168 opcodes, 455 types, monomorphic ICs)
  │      ├──▶ src/stage3d/ (42-op AGAL v1/v2 → HLSL 5.0 + GLSL 3.30 / ES 3.00, CF3D v1)
  │      └──▶ src/jit/     (AVM2 ABC → WebAssembly 1.0 JIT, CFJT / CFJS)
  ▼
src/runtime/ (Persistent Live Session + 256 MiB LRU + 4,096-Slot Multi-SWF + CFFR v3/v4 + 121B telemetry)
  │
  ├──▶ Windows Desktop ──▶ host/src/cf_d3d11.c + cf_io.c + cf_main.c (Win32 + D3D11 + winmm + async WinHTTP + WinSock2)
  ├──▶ Linux / macOS   ──▶ host/src/cf_gl.c + cf_main_linux.c / cf_main_macos.m + cf_io_posix.c (OpenGL 3.3 Core + X11/Cocoa + POSIX I/O)
  ├──▶ Web Player      ──▶ web/ (WASM + WebGL2 + Web Audio + fetch/WebSocket/localStorage)
  └──▶ Chrome Ext MV3  ──▶ extension/ (Auto-replaces <object>/<embed> Flash embeds + standalone SWF player tab)
```

## Downloads

Pre-built installers, portable builds, and the Chrome Extension are published on the [GitHub Releases](https://github.com/mystique09/clever-flash/releases) page:

- **Windows (x64):** `CleverFlash-windows-x64-setup.exe` (installer with `.swf` file association) or portable `CleverFlash-windows-x64.zip`
- **macOS (Apple Silicon):** `CleverFlash-macos-arm64.dmg` (drag-to-Applications installer) or `CleverFlash-macos-arm64.tar.gz`
- **Linux (x64):** `CleverFlash-linux-x64.deb` (Debian/Ubuntu package) or portable `CleverFlash-linux-x64.tar.gz`
- **Chrome Extension (MV3):** `CleverFlash-chrome-extension.zip` (drag onto `chrome://extensions` with Developer mode enabled)
- **Web WASM Bundle:** `CleverFlash-web-wasm.zip`

## Quick Start

### 1. Build & Verify Everything (Windows: 142 BV Proofs + Desktop + WASM + Chrome Extension)

```powershell
.\build.ps1
```

(`.\build.ps1` automatically packages the Chrome extension into `build/extension/` and `dist/CleverFlash-chrome-extension.zip`; you can also run `.\tools\package_extension.ps1` or `python3 tools/package_extension.py` standalone.)

### 2. Run Desktop Native Player

```powershell
# Launch interactive Desktop GUI (URL bar, Open .SWF, Drag & Drop, Demos, Console)
.\dist\CleverFlash.exe

# Built-in showcase demos (0..5)
.\dist\CleverFlash.exe --demo 4
.\dist\CleverFlash.exe --demo 5

# Open any local FWS / CWS / ZWS (LZMA) .swf file or direct HTTP(S) SWF URL
.\dist\CleverFlash.exe path\to\movie.swf --base-dir path\to\assets
.\dist\CleverFlash.exe https://example.com/movie.swf

# Inspect & render library-only asset SWFs (e.g. sprite sheets / symbol libraries with empty root timelines)
.\dist\CleverFlash.exe path\to\library.swf --list-symbols
.\dist\CleverFlash.exe path\to\library.swf --preview-symbols --fit-stage

# Run the AVM2 ABC -> WebAssembly 1.0 JIT compiler benchmark
.\dist\CleverFlash.exe --jit-bench

# Headless 4x MSAA GPU screenshot + telemetry report
.\dist\CleverFlash.exe --demo 5 --frames 15 --offline --type "!!" --capture screenshots\demo5.bmp --width 960 --height 600
```

### 3. Build Desktop Player on Linux or macOS (OpenGL 3.3 Core)

```bash
# Generate C core from pure CleverLang
clever c src/clever_flash.clvr -o build/clever_flash.c

# Build native OpenGL 3.3 desktop player (Linux X11/GLX or macOS Cocoa/OpenGL)
./tools/build_desktop_posix.sh
./dist/CleverFlash path/to/movie.swf
```

### 4. Install the Chrome Extension (Unpacked or Release Zip)

1. Build or download `CleverFlash-chrome-extension.zip` (or generate `build/extension/` via `python3 tools/package_extension.py`).
2. Open `chrome://extensions`, enable **Developer mode**, and click **Load unpacked** → select `build/extension/` (or extract the release zip).
3. Visit any page with Flash `<object>`/`<embed>` content, or click the CleverFlash toolbar icon → **Open Player Tab** to load local `.swf` files or URLs directly.

**Opt-out & Self-Hosted Coexistence:**
- Users can disable the extension globally or per-site from the extension popup; when disabled, the `Shockwave Flash` plugin polyfill (`plugin_polyfill.js`) is dynamically unregistered via `chrome.scripting` so `navigator.plugins` stays untouched.
- Pages can opt out of extension replacement with `<meta name="cleverflash-extension" content="disable">`, `<html data-cleverflash-disable>`, or per-element `data-cleverflash-ignore` (on the `<object>`/`<embed>` or any ancestor).
- Sites that self-host CleverFlash WASM can set `window.CleverFlashRuntime` or `data-cleverflash-selfhosted` to prevent extension hijacking. When checking `navigator.plugins` for native Flash, self-hosted sites should ignore the extension polyfill by checking `window.__cleverFlashPluginPolyfill` or `plugin.filename === "cleverflash.js"` (matching Ruffle's `ruffle.js` convention).
- Embedded SWFs support two-way `ExternalInterface` (`ExternalInterface.call` including dotted host paths and Promise/sync return values, plus `ExternalInterface.addCallback` exposed on the host `<iframe id="...">` element) across the extension iframe boundary via a per-embed verified `postMessage` channel.

### 5. Run WebAssembly + WebGL2 Browser Player

Serve the project root over HTTP and open `http://localhost:8080/web/`:

```bash
python3 -m http.server 8080
```

For Flash SWFs using raw TCP `Socket` / `XMLSocket` inside a web browser, you can optionally run the zero-dependency loopback WebSocket-to-TCP bridge (`tools/cf_tcp_bridge.c`) and configure its `ws://127.0.0.1:9340` endpoint in the player UI or extension popup.

### 6. Electrobun + WASM Standalone App Template (`examples/electrobun/`)

Want to ship a lightweight cross-platform desktop wrapper around CleverFlash WASM with **no terminal window** and **no external sidecar binary**? See [`examples/electrobun/`](examples/electrobun/README.md) — Electrobun's Bun main process runs an in-process loopback HTTP proxy and allowlisted WebSocket ↔ raw TCP bridge (`Bun.serve` + `Bun.connect`) automatically when the window launches.

## Built-in Showcase Demos (`--demo 0..5`)

| Demo | SWF / VM | Highlights |
| :---: | :--- | :--- |
| **`0`** | FWS v10 / AVM2 | Linear & radial gradients, quadratic Bézier torus cutout hole, moving `clipDepth` bitmap mask, nested `DefineSprite`, interactive `DefineButton2` |
| **`1`** | FWS v10 / AVM1 | Loop-Blinn curve stress test (24 orbiting curved rings and concave stars) |
| **`2`** | FWS v8 / **AVM1** | Live scripted AS1/AS2 (`onEnterFrame`, `Math`, `Key.isDown`, `onMouseDown`, `trace()`, procedural `MovieClip` Loop-Blinn graphics) |
| **`3`** | FWS v10 / **AVM2** | Live scripted AS3 (`SymbolClass`, `Sprite.graphics`, `ENTER_FRAME`, `Point`/`ByteArray`/`Vector.<T>`, try/catch, `trace()`) |
| **`4`** | FWS v10 / **AVM2 + Stage3D** | `PlaceObject3` Glow/DropShadow/Blur/ColorMatrix filters, `add`/`screen`/`multiply` blends, embedded 4-bit IMA-ADPCM chime, E4X + RegExp traces, live rotating **Stage3D AGAL 3D cube** |
| **`5`** | FWS v10 / **AVM2 Full Suite** | Pure-CleverLang **MP3 Layer III**, `DefineScalingGrid` **9-slice** panel, live editable **`TextField`** (`Event.CHANGE`), **`Loader.loadBytes()`** child SWF + `ApplicationDomain.getDefinition()`, **AMF3** `ByteArray` + `.sol` **`SharedObject`** + `URLLoader` (`CFIO` v1), **`BitmapData`** (`perlinNoise`/`floodFill`/`draw`), `Graphics.drawGraphicsData()`, **`Matrix3D`** (`invert`/`decompose`), `ConvolutionFilter` & `GradientGlowFilter` |

## Documentation

- [SWF, AVM1 & AVM2 API Coverage Matrix](docs/notes/avm1-avm2-api-roadmap-2026-12-29.md)
- [Phase 1: Core SWF, Loop-Blinn GPU Renderer & Formal Proofs](docs/notes/phase-1-core-swf-renderer-2026-12-29.md)
- [Phase 2 & 3: SWF 1.5, AVM1 VM, AVM2 VM & Dual-Host Integration](docs/notes/phase-2-3-avm1-avm2-vms-2026-12-29.md)
- [Phase 4 & 5: Media, GPU Filters, BlendModes, E4X/RegExp, Stage3D AGAL & ABC→WASM JIT](docs/notes/phase-4-5-media-filters-stage3d-jit-2026-12-29.md)
- [Phase 6: Pure-CleverLang MP3, Networking/AMF/LSO, Multi-SWF Loader, 9-Slice, Interactive TextField & 142/142 BV Proofs](docs/notes/phase-6-networking-mp3-9slice-textfield-2026-12-29.md)

## License

Licensed under the [MIT License](LICENSE).
