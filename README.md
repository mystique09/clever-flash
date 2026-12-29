# CleverFlash

A clean-slate, high-performance, formally verified **Adobe Flash (SWF) emulator** with **both AVM1 (AS1/AS2) and AVM2 (AS3)** virtual machines, **GPU pixel filters & blend modes**, **SWF audio/video**, **Stage3D AGAL transpilation**, and an **AVM2 ABC → WebAssembly 1.0 JIT**—written in **100% pure CleverLang** (`0 unsafe`, `0 extern`, `caps = []`), compiling identically to **Native Desktop (Direct3D 11, zero external DLLs)** and **WebAssembly (`wasm32-freestanding` + WebGL2)**.

## Highlights (v0.3.0 — Phases 1–5 Complete)

- **100% Pure CleverLang Core (`34` modules, `41,826` lines, `1,763` functions, `0 unsafe`, `0 extern`, `caps = []`):** Compiles from one codebase to a zero-DLL Windows Direct3D 11 + `waveOut` desktop player and a zero-import `wasm32-freestanding` + WebGL2 + Web Audio browser player.
- **Zero CPU Triangulation — 4× MSAA Loop-Blinn + Stencil-Then-Cover:** Flash's dual-fill quadratic Bézier edges, `DefineMorphShape1/2`, and `DefineFont1..3` vector glyphs compile straight into hardware Loop-Blinn curve triangles (`u² - v < 0`) evaluated per-MSAA-sample (`SV_SampleIndex` in HLSL 5.0) with a formally verified 8-bit hardware stencil protocol for cutout holes and 126-level nested `clipDepth` masks.
- **GPU Pixel Filters & All 14 Flash BlendModes (`CFGR` v2):** Parses all 8 `PlaceObject3` `FILTERLIST` types (DropShadow, Blur, Glow, Bevel, GradientGlow/Bevel, Convolution, 4×5 ColorMatrix) and all 14 `BlendMode`s (`normal`, `layer`, `multiply`, `screen`, `lighten`, `darken`, `difference`, `add`, `subtract`, `invert`, `alpha`, `erase`, `overlay`, `hardlight`) using a pooled 4-level offscreen 4× MSAA render-target stack.
- **SWF Audio Mixer & Screen Video v1 (`src/media/`):** 32-channel 44.1 kHz stereo software PCM mixer with fixed-point resampling and C1 soft-clipping, 2/3/4/5-bit mono/stereo IMA-ADPCM + 8/16-bit PCM + MP3 header parsing (`DefineSound`, `StartSound`, `SoundStreamHead[2]`/`SoundStreamBlock`, AVM1 `Sound`, AVM2 `flash.media.{Sound,SoundChannel,SoundTransform,SoundMixer}`), plus `DefineVideoStream`/`VideoFrame` Screen Video v1 (`codecId == 3`) keyframe and delta-interframe RGBA8 decoding.
- **Full AVM1 & AVM2 VMs + E4X XML + Bounded NFA RegExp:**
  - **AVM1:** All **100/100** Flash 3–8 opcodes, **26** built-in classes/singletons (`219` bound native methods, incl. `XML`, `XMLNode`, `Sound`), `DefineButton`/`DefineButton2` `BUTTONCONDACTION`, `PlaceObject2/3` `CLIPACTIONS`, `MovieClip` Drawing API → Loop-Blinn, `Try`/`Catch`/`Finally`, `Extends`, keyboard/mouse input, and live `trace()`.
  - **AVM2:** Lazy ABC **46.16 + 47.16** parser (Harman AIR 51 compatible), all **168/168** AVM2 opcodes (incl. Alchemy and live E4X `getdescendants`/`esc_xelem`/`esc_xattr`/`checkfilter`), **176 registered native classes** (`147 flash.*` + `28` top-level + `Vector.<T>`), flat-arena E4X `XML`/`XMLList`, ReDoS-bounded NFA `RegExp` + `String.{match,replace,search,split}`, `ByteArray` w/ zlib/deflate, and real AS3 execution verified on `LoaderCore.swf`, `Loader3.swf` (ZWS), `VwWheel.swf`, and `Game3089-WS.raw.swf`.
- **Stage3D + AGAL v1/v2 Dual Shader Transpiler (`src/stage3d/`):** Decodes all **42 active AGAL v1/v2 opcodes** and auto-transpiles to both **Direct3D 11 HLSL 5.0** (`5/5` verified via `d3dcompiler_47.dll`) and **WebGL2 GLSL ES 3.00**, backed by a flat-arena `Context3D` state machine (`CF3D` v1 inside `CFGR` v2 `CMD_STAGE3D_STREAM`) and live rotating 3D cube in Demo `#4`.
- **AVM2 ABC → WebAssembly 1.0 Binary JIT (`src/jit/`):** Compiles hot numeric, bitwise, and control-flow AVM2 methods (including arbitrary loops and `lookupswitch` via structured `loop` + `br_table` lowering) directly into spec-valid `.wasm` modules exporting `"run"`. Verified compiling **`572/572`** eligible real-world methods on `Game3089-WS.raw.swf` and **`21/21`** on `LoaderCore.swf`, with bit-exact V8 `WebAssembly.Instance` results against the AVM2 interpreter.
- **103 Machine-Checked SAT/LRAT Formal Safety Laws (`src/proofs/laws.clvr`):** **`103/103`** proven & manifest-verified by CleverLang's kernel (**`181/181`** randomized property tests passing, `0` failed, `0` vacuous) across Sections 1–15: SWF sign-extension, RGBA/CXFORM clamping, generational handles, NaN-boxing handle-forgery impossibility, LRU budgets, 8-bit stencil/`clipDepth`, LZMA1 bounds, ActionScript shifts, ABC `u30`/`s24`, morph interpolation, ADPCM/mixer bounds, AGAL bitfield bijections, WASM LEB128 emitter bounds, and GPU filter stack / BlendMode / RegExp ReDoS / XML depth invariants.

## Architecture Overview

```text
SWF (FWS / CWS / ZWS LZMA)
  │
  ▼
src/swf/ (Zero-copy parser + 19-slot O(1) CFSW v3)
  ├──▶ src/media/   (IMA-ADPCM, PCM, 32-ch 44.1 kHz mixer, Screen Video v1)
  ├──▶ src/vm/      (Flat-arena GC heap, Loop-Blinn Graphics, E4X XML, NFA RegExp)
  ├──▶ src/avm1/    (100 opcodes, 26 classes/singletons, Button/Clip actions)
  ├──▶ src/avm2/    (Lazy ABC 46.16/47.16, 168 opcodes, 176 native classes)
  │      ├──▶ src/stage3d/ (42-op AGAL v1/v2 → HLSL 5.0 + GLSL ES 3.00, CF3D v1)
  │      └──▶ src/jit/     (AVM2 ABC → WebAssembly 1.0 JIT, CFJT / CFJS)
  ▼
src/runtime/ (DisplayList + 16 MiB LRU + CFVM v2 delta + CFFR v2 + 113B telemetry)
  │
  ├──▶ CFGR v2 + CF3D v1 + Stereo PCM ──▶ host/ (Win32 + D3D11 + waveOut, 0 DLLs)
  └──▶ CFGR v2 + CF3D v1 + Stereo PCM ──▶ web/  (WASM + WebGL2 + Web Audio + V8 JIT)
```

| Layer | Modules | Key Contracts |
| :--- | :--- | :--- |
| **SWF & Media** | `src/swf/*`, `src/media/*` | `CFSW` v3 (208 B dir, 19 O(1) slots), `CFLS` load bundle, 44.1 kHz stereo I16 PCM |
| **VMs & Scripting** | `src/vm/*`, `src/avm1/*`, `src/avm2/*` | NaN-boxed `Value64`, `CFVM` v2 delta state, E4X `XML`/`XMLList`, ReDoS-bounded `RegExp` |
| **GPU, 3D & JIT** | `src/render/*`, `src/stage3d/*`, `src/jit/*` | `CFGR` v2 (12 opcodes), `CF3D` v1 (Stage3D), `CFJT`/`CFJS` (WASM 1.0 JIT) |
| **Runtime & Proofs** | `src/runtime/*`, `src/proofs/laws.clvr` | `CFFR` v2 (24 B header), `113 B` `FrameTelemetry`, `103/103` BV proofs |

## Built-in Showcase Demos (`--demo 0..4`)

| Demo | SWF / VM | Highlights |
| :---: | :--- | :--- |
| **`0`** | FWS v10 / AVM2 | Linear & radial gradients, quadratic Bézier torus cutout hole, moving `clipDepth` bitmap mask, nested `DefineSprite`, interactive `DefineButton2` |
| **`1`** | FWS v10 / AVM1 | Loop-Blinn curve stress test (24 orbiting curved rings and concave stars) |
| **`2`** | FWS v8 / **AVM1** | Live scripted AS1/AS2 (`onEnterFrame`, `Math`, `Key.isDown`, `onMouseDown`, `trace()`, procedural `MovieClip` Loop-Blinn graphics) |
| **`3`** | FWS v10 / **AVM2** | Live scripted AS3 (`SymbolClass` `DemoMain`, `Sprite.graphics`, `ENTER_FRAME`, `Point`/`ByteArray`/`Vector.<T>`, try/catch, `trace()`) |
| **`4`** | FWS v10 / **AVM2 + Stage3D** | `PlaceObject3` Glow/DropShadow/Blur/ColorMatrix filters, `add`/`screen`/`multiply` blends, embedded 4-bit IMA-ADPCM chime, E4X + RegExp traces, live rotating **Stage3D AGAL 3D cube** |

## Quick Start

### Build & Verify Everything (103 BV Proofs + Desktop D3D11 + WASM)

```powershell
.\build.ps1
```

### Run Desktop Native Player

```powershell
# Showcase #0 (Gradients, Loop-Blinn hole, clipDepth bitmap mask, nested sprite, button)
.\dist\clever_flash.exe

# Built-in Demos: 0=Showcase, 1=Curve Stress, 2=AVM1 Script, 3=AVM2 AS3, 4=Filters+Audio+Stage3D
.\dist\clever_flash.exe --demo 2
.\dist\clever_flash.exe --demo 3
.\dist\clever_flash.exe --demo 4

# Any real FWS / CWS / ZWS (LZMA) .swf file
.\dist\clever_flash.exe path\to\game.swf

# Run the AVM2 ABC -> WebAssembly 1.0 JIT compiler benchmark (optional SWF scan)
.\dist\clever_flash.exe --jit-bench
.\dist\clever_flash.exe path\to\game.swf --jit-bench

# Headless 4x MSAA GPU screenshot + RAM/FPS/trace/filter/Stage3D benchmark
.\dist\clever_flash.exe path\to\game.swf --capture screenshots\out.bmp --frames 30 --width 960 --height 600
```

Desktop controls: `1`–`5` (Switch Demos `0`–`4`), `P` (Play/Pause), `[` / `]` (Step Frame), `Arrows`/`WASD` (Forwarded to AVM1 `Key.isDown` & AVM2 `KeyboardEvent`), `R` (Reset), `J` (JIT Scan/Demo), `Esc` (Quit).

### Run WebAssembly + WebGL2 Browser Player

Serve the project root over HTTP and open `http://localhost:8080/web/`:

```powershell
py -m http.server 8080
```

Includes buttons for Demos `0`–`4`, drag-and-drop `.swf` loading, live keyboard/mouse forwarding, Web Audio stereo PCM playback (with mute/unmute), a live ActionScript `trace()` console, and a live V8 **ABC → WASM JIT** runner (`WebAssembly.validate()` + `WebAssembly.instantiate()`).

## Documentation

- [Complete Ruffle-Aligned SWF, AVM1 & AVM2 API Gap Matrix (2026-12-29)](docs/notes/avm1-avm2-api-roadmap-2026-12-29.md)
- [Phase 1: Core SWF, Loop-Blinn GPU Renderer & Formal Proofs (2026-12-29)](docs/notes/phase-1-core-swf-renderer-2026-12-29.md)
- [Phase 2 & 3: SWF 1.5, AVM1 VM, AVM2 VM & Dual-Host Integration (2026-12-29)](docs/notes/phase-2-3-avm1-avm2-vms-2026-12-29.md)
- [Phase 4 & 5: Media, GPU Filters, BlendModes, E4X/RegExp, Stage3D AGAL & ABC→WASM JIT (2026-12-29)](docs/notes/phase-4-5-media-filters-stage3d-jit-2026-12-29.md)
