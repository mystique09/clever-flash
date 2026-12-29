# CleverFlash

A clean-slate, high-performance, formally verified **Adobe Flash (SWF) emulator** with **both AVM1 (AS1/AS2) and AVM2 (AS3)** virtual machines, **pure-CleverLang MP3 Layer III audio**, **GPU pixel filters & blend modes**, **live networking / AMF0+AMF3 / persistent `.sol` LSO**, **multi-SWF `Loader`**, **9-slice scaling**, **interactive `TextField`**, **Stage3D AGAL transpilation**, and an **AVM2 ABC → WebAssembly 1.0 JIT**—written in **100% pure CleverLang** (`0 unsafe`, `0 extern`, `caps = []`), compiling identically to **Native Desktop (Direct3D 11, zero external DLLs)** and **WebAssembly (`wasm32-freestanding` + WebGL2)**.

## Highlights (v0.4.0 — Phases 1–6 Complete)

- **100% Pure CleverLang Core (`41` modules, `59,506` lines, `2,164` functions, `0 unsafe`, `0 extern`, `caps = []`):** Compiles from one codebase to a zero-DLL Windows Direct3D 11 + `winmm` + `WinHTTP` + `WinSock2` desktop player and a zero-import `wasm32-freestanding` + WebGL2 + Web Audio + `fetch`/`WebSocket` browser player.
- **Zero CPU Triangulation — 4× MSAA Loop-Blinn + Stencil-Then-Cover + 9-Slice:** Flash's dual-fill quadratic Bézier edges, `DefineMorphShape1/2`, `DefineScalingGrid` (9-slice scaling preserving crisp 1:1 rounded corners), and `DefineFont1..3` vector glyphs compile straight into hardware Loop-Blinn curve triangles (`u² - v < 0`) evaluated per-MSAA-sample (`SV_SampleIndex` in HLSL 5.0) with a formally verified 8-bit hardware stencil protocol for cutout holes and 126-level nested `clipDepth` masks.
- **Pure-CleverLang MP3 Layer III Audio + Frame-Synced `SoundStreamBlock` (`src/media/`):** Full ISO/IEC 11172-3 & 13818-3 MPEG-1/2/2.5 Layer III decoder (512 B bit reservoir, all 32 Huffman tables, M/S & intensity joint-stereo, 36/12-pt IMDCT, 32-band polyphase synthesis) cross-checked **7/7** against `ffmpeg` at **`102.9–104.7 dB` SNR** (`corr = 1.000000`, `maxDiff = 1` LSB) and **`98.2 dB` SNR** on real Flash SWF `maps/arena.swf`, plus 32-channel 44.1 kHz stereo mixing, 2/3/4/5-bit IMA-ADPCM, 8/16-bit PCM, `StartSound2`, `DefineButtonSound`, and Screen Video v1 (`codecId == 3`).
- **Live Networking, AMF0/AMF3, `.sol` LSO & Multi-SWF `Loader` (`src/net/`, `src/runtime/`):** Pure-data bidirectional `CFIO` v1 protocol powering `URLLoader`, `URLStream`, `Socket`, `XMLSocket`, `NetConnection` AMF0/AMF3 RPC + `Responder`, persistent Adobe `"TCSO"` `.sol` `SharedObject`, `ExternalInterface`, `LoadVars`, and `MovieClipLoader`—paired with a 16-slot / 16 MiB multi-SWF `ChildSwfSlot` registry for `Loader.load()` / `loadBytes()` / `loadMovie()` + `ApplicationDomain.getDefinition()`.
- **GPU Pixel Filters (`CFGR` v3) & All 14 Flash BlendModes:** Lossless `PlaceObject3`/`PlaceObject4` `FILTERLIST` + AS2/AS3 `filters` covering DropShadow, Blur, Glow, Bevel, 4×5 ColorMatrix, N×M Convolution, DisplacementMap, GradientGlow, and GradientBevel via a pooled 4-level 4× MSAA offscreen RT stack, plus all 14 Flash `BlendMode`s.
- **Interactive `TextField` + HTML/CSS `StyleSheet`, Full `BitmapData` & 3D Math (`src/vm/`):** Live keyboard/mouse `TextField` editing (caret, selection, `maxChars`, `restrict`, password masking, `Event.CHANGE`), Flash HTML + CSS `StyleSheet`, built-in 8×12 Loop-Blinn vector fallback font, full `BitmapData` pixel/vector engine (`draw`, `applyFilter`, `perlinNoise`, `floodFill`, `threshold`, `hitTest`, `pixelDissolve`, etc. + GPU texture upload), `Graphics.drawGraphicsData`/`drawPath`/`drawTriangles`, and 100% of `flash.geom` (`Matrix3D`, `Vector3D`, `Orientation3D`, `PerspectiveProjection`, `Utils3D`).
- **Full AVM1 & AVM2 VMs + Stage3D AGAL + ABC → WASM 1.0 JIT:**
  - **SWF & AVM1:** **62/70** SWF container tags (every runtime tag except `DefineFont4`), all **100/100** Flash 3–8 opcodes, **43** built-in classes/singletons (**275** bound native methods), `DefineButton`/`DefineButton2` `BUTTONCONDACTION`, `PlaceObject2/3/4` `CLIPACTIONS`.
  - **AVM2:** Lazy ABC **46.16 + 47.16** parser (Harman AIR 51 compatible), all **168/168** AVM2 opcodes (incl. Alchemy and E4X), **199 registered native classes** (`170 flash.*` + `28` top-level + `Vector.<T>`), flat-arena E4X `XML`/`XMLList`, ReDoS-bounded NFA `RegExp`, **42-opcode Stage3D AGAL v1/v2 → HLSL 5.0 + GLSL ES 3.00** transpiler, and an **AVM2 ABC → WebAssembly 1.0 JIT** (`590/590` compiled on `Game3089-WS.raw.swf`, `21/21` on `LoaderCore.swf`, bit-exact V8 execution).
- **142 Machine-Checked SAT/LRAT Formal Safety Laws (`src/proofs/laws.clvr`):** **`142/142`** proven & manifest-verified by CleverLang's kernel (**`220/220`** randomized property tests passing, `0` failed, `0` untested) across Sections 1–19: SWF sign-extension, CXFORM, handles, NaN-boxing, LRU budgets, 8-bit stencil/`clipDepth`, LZMA1, ActionScript shifts, ABC `u30`/`s24`, morph lerp, ADPCM/mixer, AGAL bitfields, WASM LEB128, GPU filter stack/BlendMode/RegExp/XML, **MP3 frame-size exactness**, **AMF0/AMF3 U29 & `CFIO`**, **9-slice monotonicity**, and **`TextField` caret/selection invariants**.

## Architecture Overview

```text
SWF (FWS / CWS / ZWS LZMA) + Child SWFs (Loader / loadBytes / loadMovie)
  │
  ▼
src/swf/ (Zero-copy parser + 30-slot O(1) CFSW v4 + DefineScalingGrid 9-Slice)
  ├──▶ src/media/   (MP3 Layer III, SoundStreamBlock, IMA-ADPCM, PCM, 32-ch mixer, ScreenVideo v1)
  ├──▶ src/net/     (AMF0/AMF3 codec, Adobe .sol LSO, bidirectional CFIO v1 Host I/O)
  ├──▶ src/vm/      (Flat-arena GC heap, Loop-Blinn Graphics, BitmapData, Geom3D, TextField+CSS, E4X XML, NFA RegExp)
  ├──▶ src/avm1/    (100 opcodes, 43 classes/singletons, 275 native methods, Button/Clip actions)
  ├──▶ src/avm2/    (Lazy ABC 46.16/47.16, 168 opcodes, 199 native classes)
  │      ├──▶ src/stage3d/ (42-op AGAL v1/v2 → HLSL 5.0 + GLSL ES 3.00, CF3D v1)
  │      └──▶ src/jit/     (AVM2 ABC → WebAssembly 1.0 JIT, CFJT / CFJS)
  ▼
src/runtime/ (DisplayList + 16 MiB LRU + Multi-SWF ChildSwfSlots + CFVM v3 + CFFR v3 + 121B telemetry)
  │
  ├──▶ CFGR v3 + CF3D v1 + PCM + CFIO v1 ──▶ host/ (Win32 + D3D11 + waveOut + WinHTTP + WinSock2, 0 DLLs)
  └──▶ CFGR v3 + CF3D v1 + PCM + CFIO v1 ──▶ web/  (WASM + WebGL2 + Web Audio + fetch/WS/localStorage + V8 JIT)
```

| Layer | Modules | Key Contracts |
| :--- | :--- | :--- |
| **SWF, Media & Net** | `src/swf/*`, `src/media/*`, `src/net/*` | `CFSW` v4 (`316 B` dir, 30 O(1) slots), `CFLS` bundle, 44.1 kHz stereo I16 PCM (MP3/ADPCM/PCM), `CFIO` v1, AMF0/AMF3 `.sol` |
| **VMs & Scripting** | `src/vm/*`, `src/avm1/*`, `src/avm2/*` | NaN-boxed `Value64`, `CFVM` v3 delta state, `BitmapData`, `Matrix3D`, `TextField`+CSS, E4X `XML`/`XMLList`, NFA `RegExp` |
| **GPU, 3D & JIT** | `src/render/*`, `src/stage3d/*`, `src/jit/*` | `CFGR` v3 (12 opcodes, 9 filter kinds), `CF3D` v1 (Stage3D), `CFJT`/`CFJS` (WASM 1.0 JIT) |
| **Runtime & Proofs** | `src/runtime/*`, `src/proofs/laws.clvr` | `CFFR` v3 (`28 B` header), `121 B` `FrameTelemetry`, `cfStepFrameEx`, `cfInspectSwfSymbols`, `142/142` BV proofs |

## Built-in Showcase Demos (`--demo 0..5`)

| Demo | SWF / VM | Highlights |
| :---: | :--- | :--- |
| **`0`** | FWS v10 / AVM2 | Linear & radial gradients, quadratic Bézier torus cutout hole, moving `clipDepth` bitmap mask, nested `DefineSprite`, interactive `DefineButton2` |
| **`1`** | FWS v10 / AVM1 | Loop-Blinn curve stress test (24 orbiting curved rings and concave stars) |
| **`2`** | FWS v8 / **AVM1** | Live scripted AS1/AS2 (`onEnterFrame`, `Math`, `Key.isDown`, `onMouseDown`, `trace()`, procedural `MovieClip` Loop-Blinn graphics) |
| **`3`** | FWS v10 / **AVM2** | Live scripted AS3 (`SymbolClass` `DemoMain`, `Sprite.graphics`, `ENTER_FRAME`, `Point`/`ByteArray`/`Vector.<T>`, try/catch, `trace()`) |
| **`4`** | FWS v10 / **AVM2 + Stage3D** | `PlaceObject3` Glow/DropShadow/Blur/ColorMatrix filters, `add`/`screen`/`multiply` blends, embedded 4-bit IMA-ADPCM chime, E4X + RegExp traces, live rotating **Stage3D AGAL 3D cube** |
| **`5`** | FWS v10 / **AVM2 Phase 6 Full** | Real **MP3 Layer III** chime, `DefineScalingGrid` **9-slice** panel, live editable **`TextField`** (`Event.CHANGE`), **`Loader.loadBytes()`** child SWF + `ApplicationDomain.getDefinition()`, **AMF3** `ByteArray` + `.sol` **`SharedObject`** + `URLLoader` (`CFIO` v1), **`BitmapData`** (`perlinNoise`/`floodFill`/`draw`), `Graphics.drawGraphicsData()`, **`Matrix3D`** (`invert`/`decompose`), `ConvolutionFilter` & `GradientGlowFilter` |

## Quick Start

### Build & Verify Everything (142 BV Proofs + Desktop D3D11 + WASM)

```powershell
.\build.ps1
```

### Run Desktop Native Player

```powershell
# Showcase #0 (Gradients, Loop-Blinn hole, clipDepth bitmap mask, nested sprite, button)
.\dist\clever_flash.exe

# Built-in Demos: 0=Showcase, 1=Curve Stress, 2=AVM1, 3=AVM2, 4=Filters+Stage3D, 5=Phase 6 Full
.\dist\clever_flash.exe --demo 4
.\dist\clever_flash.exe --demo 5

# Any real FWS / CWS / ZWS (LZMA) .swf file (with optional base directory for relative loads)
.\dist\clever_flash.exe path\to\game.swf --base-dir path\to\assets

# Inspect & render library-only asset SWFs (e.g. AQW armors/weapons with empty root timelines)
.\dist\clever_flash.exe path\to\library.swf --list-symbols
.\dist\clever_flash.exe path\to\library.swf --preview-symbols --fit-stage

# Run the AVM2 ABC -> WebAssembly 1.0 JIT compiler benchmark (optional SWF scan)
.\dist\clever_flash.exe --jit-bench
.\dist\clever_flash.exe path\to\game.swf --jit-bench

# Headless 4x MSAA GPU screenshot + RAM/FPS/trace/filter/Stage3D/IO benchmark (with live TextField typing)
.\dist\clever_flash.exe --demo 5 --frames 15 --offline --type "!!" --capture screenshots\demo5.bmp --width 960 --height 600
```

Desktop controls: `F1`–`F6` (Switch Demos `0`–`5`), typing directly into focused Flash `TextField`s (`WM_CHAR` + Backspace/Delete/Enter/Arrows/Home/End/Ctrl+A), `P` (Play/Pause), `[` / `]` (Step Frame), `R` (Reset), `J` (JIT Scan/Demo), `Esc` (Quit).

### Run WebAssembly + WebGL2 Browser Player

Serve the project root over HTTP and open `http://localhost:8080/web/`:

```powershell
py -m http.server 8080
```

Includes buttons for Demos `0`–`5`, drag-and-drop `.swf` loading with a **Preview Symbols** toggle for library-only SWFs, live `TextField` typing & keyboard/mouse forwarding, Web Audio stereo PCM playback (MP3/ADPCM/PCM with mute/unmute), live browser `CFIO` v1 (`fetch`, `WebSocket`, `localStorage` `.sol`, `ExternalInterface`), live ActionScript `trace()` console, and a live V8 **ABC → WASM JIT** runner (`WebAssembly.validate()` + `WebAssembly.instantiate()`).

## Documentation

- [Complete Ruffle-Aligned SWF, AVM1 & AVM2 API Gap Matrix (2026-12-29)](docs/notes/avm1-avm2-api-roadmap-2026-12-29.md)
- [Phase 1: Core SWF, Loop-Blinn GPU Renderer & Formal Proofs (2026-12-29)](docs/notes/phase-1-core-swf-renderer-2026-12-29.md)
- [Phase 2 & 3: SWF 1.5, AVM1 VM, AVM2 VM & Dual-Host Integration (2026-12-29)](docs/notes/phase-2-3-avm1-avm2-vms-2026-12-29.md)
- [Phase 4 & 5: Media, GPU Filters, BlendModes, E4X/RegExp, Stage3D AGAL & ABC→WASM JIT (2026-12-29)](docs/notes/phase-4-5-media-filters-stage3d-jit-2026-12-29.md)
- [Phase 6: Pure-CleverLang MP3, Networking/AMF/LSO, Multi-SWF Loader, 9-Slice, Interactive TextField & 142/142 BV Proofs (2026-12-29)](docs/notes/phase-6-networking-mp3-9slice-textfield-2026-12-29.md)
