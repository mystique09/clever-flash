# CleverFlash v0.2.0 — Phase 1.5, Phase 2 (AVM1) & Phase 3 (AVM2) Engineering Report

**Date:** 2026-12-29  
**Project:** `F:\Dev\clever-flash`  
**Toolchain:** CleverLang `0.4.3`, `clang 23.1.3`, `zig 0.15.1` (`wasm32-freestanding`), zero Rust, zero Node.js, zero external DLLs.

---

## 1. Executive Summary

Building on Phase 1's pure-CleverLang Loop-Blinn SWF renderer, we shipped a full **dual-VM (AVM1 + AVM2) Flash emulator** in **100% pure CleverLang (`0 unsafe`, `0 extern`, `caps = []`)** compiling to both **Native Desktop Direct3D 11 (`1.94 MB`, 0 DLLs)** and **WebAssembly (`1.14 MB`, 0 external imports)**—verified across **60/60 machine-checked SAT/LRAT BV formal proofs**, **138/138 property tests**, 4 built-in showcases (including live scripted AVM1 & AVM2 SWFs), 8 real production SWFs (`large-avm2-app`, `child-loader`, `zws-loader` ZWS AIR 51, `asset-bundle-a`, `shared-assets`), and live 120 FPS WebGL2 browser execution.

See the complete Ruffle-aligned API tracking checklist in [avm1-avm2-api-roadmap-2026-12-29.md](./avm1-avm2-api-roadmap-2026-12-29.md).

---

## 2. Subsystems Delivered

### 2.1 SWF Phase 1.5 Completeness & 25× Steady CPU Win (`src/swf/`, `src/runtime/`)
- **Pure-CleverLang `ZWS` (LZMA1) Decompressor (`src/swf/lzma.clvr`):** Full range-decoder + 12-state context machine verified decompressing real Harman AIR 51 `zws-loader.swf` (`105,114 B → 106,624 B` in `5.41 ms`, `23.14 MB` WS).
- **4× MSAA Loop-Blinn Vector Typography (`src/swf/font_text.clvr`):** Lazy per-glyph `DefineFont1/2/3` (`10`/`48`/`75`) decoding compiled straight into Loop-Blinn quadratic Bézier batches for `DefineText1/2` (`11`/`33`) and `DefineEditText` (`37`) with HTML stripping, word-wrap, alignment, and zero bitmap font atlases. Verified rendering all 28 fonts / 370 static texts / 428 edit texts on `large-avm2-app.swf` and serif `"Loading..."` on `child-loader.swf`.
- **MorphShapes & Legacy Bitmaps (`src/swf/morph.clvr`, `bitmap.clvr`):** `DefineMorphShape1/2` (`46`/`84`) ratio-interpolated fills (incl. focal gradients), strokes, and curves; `DefineBits` (`6`) + `JPEGTables` (`8`) merge; `DefineBinaryData` (`87`) indexing; `PlaceObject.ratio` + `CLIPACTIONS` + `DefineButton2` action spans.
- **O(1) Indexed `CFSW` v2 (`src/swf/package_codec.clvr`):** Replaced full-sprite deserialization with a 160-byte fixed directory + 12-byte/sprite index pointing into zero-copy `swfBody`. On 1,956-sprite `large-avm2-app.swf`: metadata dropped **30×** (`2.29 MB → 76.3 KB`), load dropped **2.3×** (`22.35 ms → 9.78 ms`), and warm steady CPU dropped **25×** (`4.91 ms → 0.193 ms` renderer-only / `0.48 ms` with AVM2 bridge).

### 2.2 Shared Flat-Arena VM Substrate (`src/vm/`)
- **`heap.clvr`:** Flat-arena `VmHeap` with hash-interned string pool, flat `VmObject` pool (`22` object kinds, prototype chains, property flags `DontEnum`/`DontDelete`/`ReadOnly`, dense array elements), BFS mark-sweep GC (`vmCollectGarbage`), bounded 256-line `trace()` ring buffer, deterministic PRNG, and typed auxiliary arenas (`ByteArray`, `Graphics`, `EventListener`, `Closure`, `BitmapData`).
- **`coerce.clvr`:** Version-aware ActionScript coercion (`SWF4–6`, `SWF7–8`, `AS3/AVM2`), bit-exact `ToInt32`/`ToUint32`, `parseInt`/`parseFloat`, abstract & strict equality, relational comparisons, and extended `Math` functions.
- **`graphics.clvr`:** Dynamic ActionScript `Graphics` → Loop-Blinn `CompiledShape` compiler (`beginFill`, `beginGradientFill`, `beginBitmapFill`, `lineStyle`, `moveTo`, `lineTo`, `curveTo`, `drawRect`, `drawRoundRect`, `drawCircle`, `drawEllipse`, `endFill`, `clear`).
- **`builtins_core.clvr`:** Shared `ByteArray` (BE/LE + zlib/deflate via `gzip`), `Point`, `Rectangle`, `Matrix`, `ColorTransform`, priority-sorted `EventDispatcher`, `BitmapData`, `String`/`Array`/`Math` helpers.

### 2.3 Full AVM1 Virtual Machine (`src/avm1/`)
- **All 100/100 Ruffle AVM1 opcodes (`0x00`–`0x9F`, Flash 3–8):** All 10 `Push` types (incl. SWF mixed-endian Double), `ConstantPool` snapshots, `DefineFunction`/`DefineFunction2` register preloading, `Try`/`Catch`/`Finally`/`Throw`, `With`, `Extends`/`CastOp`/`ImplementsOp`, `Enumerate2`, bounded `stepBudget`.
- **Standard Library:** 20 built-in classes + 4 singletons (`Math`, `Key`, `Mouse`, `Stage`), 208 native methods, 51 constants/properties, all 22 `MovieClip` `_` properties, full `MovieClip` Drawing API → Loop-Blinn, `onEnterFrame`/`onMouseDown`/`onKeyDown`/`setInterval`, `TextField`, `SharedObject`, `flash.geom.*`, `BitmapData`.

### 2.4 Full AVM2 (ActionScript 3) Virtual Machine (`src/avm2/`)
- **Lazy ABC Parser (`src/avm2/abc.clvr`):** Full Adobe ABC **46.16** + Harman AIR 51 **47.16** (`cpool.floats`), all 11 multinames incl. nested `TypeName 0x1D` (`Vector.<T>`), all 7 trait kinds, zero-copy lazy `(codeStart, codeLen)` method bodies. Verified `bytesConsumed == bytesTotal` across 8 real production SWFs (up to 696 classes / 5,690 methods / 720 KB bytecode).
- **AVM2 Execution Engine (`src/avm2/vm.clvr`):** All **168 AVM2 opcodes** (all 167 Ruffle opcodes `0x01`–`0xF3` incl. Alchemy `li*/si*/sxi*`, E4X, debug + 47.16 `0x22 pushfloat`), `AbcException` try/catch unwinding, `newactivation`/`newcatch`, bound closures, lazy `sinit`/`cinit`/`iinit`, `SymbolClass` document class boot.
- **`flash.*` Standard Library (`src/avm2/builtins.clvr`):** **160 registered native classes** (`131 flash.*` + `28` top-level + `__AS3__.vec::Vector`) + **26 global/package functions** covering `flash.events` (21), `flash.display` (32, incl. Loop-Blinn `Graphics`), `flash.geom` (7), `flash.utils` (8, incl. `ByteArray` + `DefineBinaryData` preload & `Dictionary` & `Timer`), `flash.text` (10), `flash.system` (6), `flash.net` (16), `flash.media` (5), `flash.ui` (6), `flash.filters` (9), `flash.external`, `flash.errors`, `flash.xml`.

### 2.5 Dual-Host Integration (`src/runtime/vm_bridge.clvr`, `host/`, `web/`)
- **Compact `CFVM` v1 Delta Codec** preserving live AVM1/AVM2 heaps, closures, graphics, timers, listeners, and `trace()` deltas identically across Desktop C11 and WebAssembly without bloating RAM or re-parsing quiescent ABCs.
- **Keyboard Forwarding (`keysMask` + `lastKeyCode`)** & **20-byte `CFFR` Envelope** with live ActionScript `trace()` transport to Desktop stdout and the Browser WebGL2 **ActionScript `trace()` Console**.
- **Built-in Showcase SWFs (`--demo 0..3`):** Vector/Mask/Bitmap (`#0`), Curve Stress (`#1`), **Live Scripted AVM1 (`#2`)**, and **Live Scripted AVM2/AS3 (`#3`)**.

---

## 3. Formal Verification & Benchmarks

### 3.1 Machine-Checked Proofs (`src/proofs/laws.clvr`)
- **`clever prove` + `--verify`:** **60 / 60 SAT/LRAT BV formal laws proven & manifest-verified** (0 failed, 0 vacuous): SWF sign-extension (6), RGBA/CXFORM clamping (5), generational handles (2), NaN-boxed `Value64` handle-forgery impossibility & disjointness (16), LRU byte-budget (4), 8-bit hardware stencil-then-cover + nested `clipDepth` (6), LZMA1 range-decoder prob/normalization bounds (5), ActionScript bitwise/shift masking (6), ABC `u30`/`s24` bounds (4), SWF tag header / morph lerp / binary-search bounds (6).
- **`clever test --n 200`:** **138 / 138 laws passed, 0 failed**.

### 3.2 Artifact Sizes & Desktop D3D11 Benchmarks (960×600, 4× MSAA)

- **Desktop Native D3D11 (`dist/clever_flash.exe`):** `1,943.0 KB` (`0` external DLLs)
- **WebAssembly (`dist/clever_flash.wasm`):** `1,141.8 KB` (`0` external imports)

| Target | SWF / VM Mode | Executed Ops / Traces | Steady CPU | Working Set | Visual / Runtime Notes |
| :--- | :--- | :--- | :---: | :---: | :--- |
| **Showcase #0** | FWS v10 / AVM2 | 0 ops / 0 traces | `0.05 ms` | `39.26 MB` | Gradients, torus hole, spotlight mask, button |
| **Showcase #1** | FWS v10 / AVM1 | 1 op / 0 traces | `0.35 ms` | `36.96 MB` | 24 orbiting curved rings + concave stars |
| **Showcase #2 (AVM1)** | FWS v8 / **AVM1** | **4,149 ops / 2 traces** | `0.30 ms` | `37.11 MB` | Live AVM1 `MovieClip` Loop-Blinn wave/orb/star |
| **Showcase #3 (AVM2)** | FWS v10 / **AVM2** | **881 ops / 8 traces** | `0.60 ms` | `35.72 MB` | Live AS3 `Sprite.graphics` + `Point`/`ByteArray`/`Vector`/try-catch |
| **`child-loader.swf`** (real) | CWS v25 / **AVM2** | **627 ops / 3 real traces** | `0.02 ms` | `42.20 MB` | Real `[child-loader]` AS3 boot traces + sword crest + `"Loading..."` |
| **`large-avm2-app.swf`** (2.17 MB) | CWS v9 / **AVM2** | **5,279 ops / 0 traps** | `0.48 ms` | `49.16 MB` | 618 nodes, 15,873 curves, full crisp vector HUD text |
| **`zws-loader.swf`** (real ZWS) | **ZWS v51 (47.16)** | **306 ops / 0 traps** | `0.00 ms` | `37.72 MB` | Pure-CleverLang LZMA1 + Harman AIR 51 ABC 47.16 |

### 3.3 Live Browser WASM + WebGL2 Verification (`http://127.0.0.1:8791/web/`)
Verified live in Chromium WebGL2 with **0 console/page errors** across all 4 demos:
- **Demo #0:** `120 FPS` · **`1.88 MB` WASM Heap** · `41.6 KB` LRU
- **Demo #1:** `120 FPS` · **`3.00 MB` WASM Heap** · `18.7 KB` LRU
- **Demo #2 (AVM1):** `0.10 ms` load · **`120 FPS`** · **`3.00 MB` WASM Heap** · `5,781` live AVM1 ops · real AVM1 traces displayed in live console
- **Demo #3 (AVM2):** `0.50 ms` load · **`120 FPS`** · **`3.31 MB` WASM Heap** · `1,745` live AVM2 ops · all 8 real AS3 traces displayed in live console

---

## 4. Remaining Gaps (Next Phases)

Tracked item-by-item in [avm1-avm2-api-roadmap-2026-12-29.md](./avm1-avm2-api-roadmap-2026-12-29.md):
- **Phase 4 (Media, Filters & Live Networking):** `DefineSound`/`StartSound`/`SoundStream*` audio mixer + ADPCM/MP3 codec bridge, `DefineVideoStream`, blend modes & pooled offscreen pixel filter shaders (`Blur`, `Glow`, `DropShadow`, `ColorMatrix`, `Bevel`), live host HTTP/Socket bridge for `URLLoader`/`Socket`/`Loader.load()`, `DefineButton2` action trigger dispatch, full `XML`/`E4X` & `RegExp` engine.
- **Phase 5 (Stage3D & JIT):** `flash.display3D` (AGAL → HLSL/WGSL transpiler), `flash.text.engine` (FTE), and hot-method **ABC → WebAssembly / native x64+arm64 JIT**.
