# CleverFlash v0.4.0 — Phase 6: Pure-CleverLang MP3, Networking/AMF/LSO, Multi-SWF Loader, 9-Slice, Interactive TextField & 142/142 BV Proofs

**Date:** 2026-12-29  
**Release:** **CleverFlash v0.4.0** (`cfVersion() = 0x00000400`)  
**Project:** `F:\Dev\clever-flash`  
**Toolchain:** CleverLang `0.4.3`, `clang 23.1.3`, `zig 0.15.1` (`wasm32-freestanding`), zero Rust, zero Node.js, zero external DLLs.

---

## 1. Executive Summary

CleverFlash v0.4.0 completes **Phase 6**, delivering pure-CleverLang **MPEG-1/2/2.5 Layer III (MP3)** audio decoding + frame-synced `SoundStreamBlock` playback, **AMF0/AMF3** binary serialization + Adobe `.sol` LSO persistence, a pure-data **`CFIO` v1** host networking/socket/`ExternalInterface` wire protocol, **multi-SWF `Loader.load()` / `loadBytes()` + `ApplicationDomain`** resolution, **`DefineScalingGrid` 9-slice scaling**, **live interactive `TextField` editing + HTML/CSS `StyleSheet`**, complete **`BitmapData` pixel/vector ops & `Matrix3D`/`Utils3D` 3D math**, **`CFGR` v3** extra GPU filter shaders (`Convolution`, `Displacement`, `GradientGlow`, `GradientBevel`), **16 newly parsed P1/P2 SWF tags** (`62/70` SWF tags `[x]`), **library SWF `--preview-symbols`** rendering, and **Showcase Demo `#5`**.

Every core module remains **100% pure CleverLang** (`0 unsafe`, `0 extern`, `caps = []`), spanning **41 `.clvr` modules (`59,506` lines, `2,164` checked functions via `clever check`)** backed by **`142 / 142` kernel-verified SAT/LRAT bit-vector formal proofs** and **`220 / 220` randomized property tests passing** (0 failed, 0 untested).

See the updated Ruffle-aligned item-by-item compatibility matrix in [avm1-avm2-api-roadmap-2026-12-29.md](./avm1-avm2-api-roadmap-2026-12-29.md).

---

## 2. Architecture & Complete `src/` Module Inventory

CleverFlash preserves a strict acyclic import DAG across all 41 modules so both the native Desktop Direct3D 11 player and freestanding `wasm32` browser module compile identically from one source tree:

```text
core ──▶ swf ──▶ render / vm / media / stage3d / net ──▶ avm1 / avm2 ──▶ jit ──▶ runtime ──▶ clever_flash.clvr
```

### Complete `src/` Module Inventory (`41` files, `59,506` lines, `2,164` checked functions, `0 unsafe`, `0 extern`, `caps = []`)

| Directory | Files | Lines | Local `fun`s | Responsibility |
| :--- | :--- | :---: | :---: | :--- |
| `src/core/` | `arena.clvr` | 292 | 50 | Generational handles, NaN-boxed `Value64`, LRU budget model, 8-bit stencil protocol, `Affine2D` & `SwfCxform` |
| `src/swf/` | `bits`, `lzma`, `bitmap`, `shape`, `font_text`, `morph`, `scale9` *(NEW)*, `tags`, `package_codec` | 5,708 | 167 | `FWS`/`CWS`/`ZWS` LZMA1, 62/70 SWF tags, `DefineScalingGrid` 9-slice, lossless `PlaceObject3/4` filters & blends, O(1) 30-slot `CFSW` v4 |
| `src/render/` | `cmdbuf.clvr` | 277 | 14 | Binary `CFGR` v3 GPU command buffer (12 opcodes; all 9 GPU filter kinds + 14 blends + Stage3D) |
| `src/media/` | `adpcm`, `audio`, `mp3` *(NEW)*, `video` | 4,558 | 124 | Pure-CleverLang MPEG-1/2/2.5 Layer III MP3 decoder & encoder, frame-synced `SoundStreamBlock`, IMA-ADPCM, raw PCM, 32-ch stereo mixer, Screen Video v1 |
| `src/net/` *(NEW)* | `amf.clvr`, `host_io.clvr` | 2,254 | 89 | Full AMF0/AMF3 codec (`0x00..0x11`), Adobe `.sol` (`"TCSO"`) LSO, AMF RPC envelopes, bidirectional `CFIO` v1 Host I/O protocol |
| `src/vm/` | `heap`, `coerce`, `graphics`, `builtins_core`, `xml`, `regexp`, `bitmap_ops` *(NEW)*, `geom3d` *(NEW)*, `textfield` *(NEW)* | 12,069 | 587 | Flat-arena GC heap, Loop-Blinn `Graphics` (`drawGraphicsData`/`drawPath`/`drawTriangles`), E4X XML, NFA RegExp, full `BitmapData` pixel/vector engine, `Matrix3D`/`Utils3D`, interactive `TextField` + HTML/CSS `StyleSheet` |
| `src/stage3d/` | `agal.clvr`, `context3d.clvr` | 2,688 | 100 | 42-opcode AGAL v1/v2 → HLSL 5.0 + GLSL ES 3.00 dual transpiler, `Context3D` arenas & `CF3D` v1 codec |
| `src/avm1/` | `builtins.clvr`, `vm.clvr` | 6,943 | 125 | 100/100 AVM1 opcodes, **43** classes/singletons (**275** bound native methods), live `CFIO` v1 `LoadVars`/`MovieClipLoader`/`XMLSocket`/`SharedObject`/`loadMovie`, interactive `TextField`+`StyleSheet`, `flash.filters.*` |
| `src/avm2/` | `abc.clvr`, `builtins.clvr`, `vm.clvr` | 11,259 | 172 | Lazy ABC 46.16/47.16 parser, 168 opcodes, **199** registered native classes (`170 flash.*` + `28` top-level + `Vector.<T>`) + 26 global/pkg funcs |
| `src/jit/` | `wasm_emit.clvr`, `abc_to_wasm.clvr` | 2,569 | 129 | WebAssembly 1.0 binary emitter & structural validator, CFG-lowering AVM2 ABC → `.wasm` JIT compiler |
| `src/runtime/` | `display.clvr`, `player.clvr`, `vm_bridge.clvr` | 6,758 | 134 | DisplayList arena, 16 MiB LRU GPU cache, multi-SWF `ChildSwfSlot` registry, 9-slice & `BitmapData` GPU namespaces, `--preview-symbols`, `CFVM` v3, `CFFR` v3 & 121-byte telemetry |
| `src/proofs/` | `laws.clvr` | 1,429 | 37 | **142** kernel-verified SAT/LRAT bit-vector formal safety laws (Sections 1–19) |
| `src/` (root) | `clever_flash.clvr`, `test_swf.clvr` | 2,702 | 78 | Public C/WASM ABI (`cfVersion`, `cfGenerateDemoSwf`, `cfLoadSwf`, `cfStepFrame`, `cfStepFrameEx`, `cfInspectSwfSymbols`, `cfJitCompileDemo`, `cfJitScanSwf`) & Demos `#0..#5` |

Verified cleanly via:
- `clever check src\clever_flash.clvr` → `ok: 2164 functions, 84 laws` (`0` errors; includes transitively checked std/gzip functions)
- `clever check src\proofs\laws.clvr` → `ok: 514 functions, 220 laws` (`0` errors)
- Source purity audit across all 41 `src/**/*.clvr` files: **`0 unsafe`**, **`0 extern`**, **`caps = []`** (`clever.toml`)

---

## 3. Binary Wire Contracts & Public ABI (v0.4.0)

### 3.1 Public C/WASM Exports (`src/clever_flash.clvr`)
- `cfVersion(): U32` → **`0x00000400`** (`v0.4.0`).
- `cfGenerateDemoSwf(sceneId: U32): Bytes` → generates real spec-compliant SWFs for **`sceneId = 0..5`** (`#5` = Phase 6 Full Showcase).
- `cfStepFrameEx(metaBytes, swfBody, stateBytes, dtMs, mouseX, mouseY, mouseButtons, ctrlFlags, keysMask, lastKeyCode, lastCharCode, ioInBytes, previewFlags): Bytes` — 13-parameter extended frame step adding live Unicode/UTF-16 character typing (`lastCharCode: U16`), inbound `CFIO` v1 host I/O responses (`ioInBytes: &Bytes`), and library preview flags (`previewFlags: U8`, `bit0 = --preview-symbols`, `bit1 = --fit-stage`). Legacy `cfStepFrame` (10 params) remains preserved as a thin wrapper.
- `cfInspectSwfSymbols(metaBytes: &Bytes): Bytes` — extracts exported `SymbolClass` entries from `CFSW` metadata as UTF-8 lines formatted `charId:SymbolName\n` (drives `--list-symbols` and Web HUD symbol counts).

### 3.2 `CFSW` v4 Metadata Directory (`src/swf/package_codec.clvr`)
- **316-byte fixed header:** `76 B` movie header (`"CFSW"`, version `4`, compression, SWF version, `isAvm2`, frameRate, frameCount, stage rect, bgColor, fileAttrs, jpegTables span, `ScriptLimits`, `Metadata` span) + **30 directory slots** (`8 B` each: `(offset: u32, countOrLen: u32)`).
- Slots `0..18` match `CFSW` v3 (`shapes`..`videoFrames`).
- Slots `19..29` add O(1) indexed Phase 6 tags:
  - `19: scalingGrids` (`18 B/entry`, Tag 78) · `20: scenes` (var, Tag 86) · `21: buttonSounds` (`74 B/entry`, Tag 17)
  - `22: startSound2s` (var, Tag 89) · `23: fontInfos` (`19 B/entry`, Tags 13/62) · `24: imports` (var, Tags 57/71)
  - `25: tabIndices` (`4 B/entry`, Tag 66) · `26: buttonCxforms` (`18 B/entry`, Tag 23) · `27: fontAlignZones` (`18 B/entry`, Tag 73)
  - `28: csmTextSets` (`18 B/entry`, Tag 74) · `29: fontNames` (var, Tag 88)

### 3.3 `CFGR` v3 GPU Command Buffer & GPU ID Namespaces (`src/render/cmdbuf.clvr`, `src/runtime/player.clvr`)
Header: `"CFGR"` (`0x52474643` LE) | **`version = 3`** (`u16`) | `reserved = 0` (`u16`) | `stageMinX, stageMinY, stageW, stageH` (`4 × f32`).

Opcodes `1..12` & `0xFF` are preserved; `CMD_FILTER_END (11)` extends filter kinds `0..4` (`DropShadow`, `Blur`, `Glow`, `Bevel`, `ColorMatrix`) with four lossless Phase 6 GPU filter payloads:

| Filter Kind | Name | Extra Wire Payload (after common 27 B header) |
| :---: | :--- | :--- |
| `5` | `FILTER_CONVOLUTION` | `matX: u8 (1..5)`, `matY: u8 (1..5)`, `divisor: f32`, `bias: f32`, `matrix[matX × matY]: f32[]` |
| `6` | `FILTER_DISPLACEMENT` | `mapTexId: u16`, `compX: u8`, `compY: u8`, `scaleX: f32`, `scaleY: f32`, `mode: u8`, `mapX: f32`, `mapY: f32` |
| `7` | `FILTER_GRADIENT_GLOW` | `stopCount: u8 (0..8)`, then `stopCount × (ratio: u8, r: u8, g: u8, b: u8, a: u8)` |
| `8` | `FILTER_GRADIENT_BEVEL` | `stopCount: u8 (0..8)`, then `stopCount × (ratio: u8, r: u8, g: u8, b: u8, a: u8)` |

**Partitioned 16-bit GPU Cache ID Namespaces (`src/runtime/player.clvr`):**
- `0x0000..0x7FFF`: Root SWF shapes, glyphs, morphs, texts & bitmaps
- `0x8000..0xDFFF`: Multi-SWF child slots (`0x8000 + (slotIdx & 0x0F) * 0x0600` — 16 isolated child SWF slots × 1,536 IDs each)
- `0xE000..0xE7FF`: 9-slice scaled shape cache (`DefineScalingGrid` / `DisplayObject.scale9Grid`)
- `0xE800..0xEFFF`: Dynamic AS2/AS3 `BitmapData` RGBA8 GPU texture uploads

### 3.4 `CFFR` v3 Frame Envelope & 121-Byte `FrameTelemetry` (`src/runtime/player.clvr`)
- **`CFFR` v3 Header (`28` bytes):**
  `"CFFR"` (`4 B`) | `nextStateLen` (`u32`) | `cmdBufLen` (`u32`) | `telLen` (`u32`) | `traceLen` (`u32`) | `audioLen` (`u32`) | **`ioOutLen` (`u32`, `@24`)**
- **Payloads:** `nextState` (`CFST` containing `CFVM` v3 delta state + persistent audio + `ChildSwfSlot`s) | `cmdBuf` (`CFGR` v3) | `tel` (**`121` bytes**) | `traceUtf8` | `audioPcmStereoI16` | **`ioOutBytes` (`CFIO` v1 requests)**.
- **`FrameTelemetry` (`121` bytes):** Bytes `0..112` match v0.3.0; bytes `113..120` append two `u32` counters:
  - `@113`: `childSwfCount` (`u32`) — active loaded child SWFs in `ChildSwfSlot` registry
  - `@117`: `pendingIoCount` (`u32`) — in-flight `CFIO` v1 requests awaiting host completion

### 3.5 `CFIO` v1 Bidirectional Host I/O Protocol (`src/net/host_io.clvr`)
Decouples networking, sockets, persistent `.sol` LSO storage, and `ExternalInterface` from the pure-CleverLang core (`0 extern`, `caps = []`) via a deterministic little-endian binary envelope:
- **10-byte container header:** `"CFIO"` (`0x4F494643` LE) | `version = 1` (`u8`) | `dir` (`u8`: `1 = Req [Core→Host]`, `2 = Resp [Host→Core]`) | `count` (`u32`).
- **8 Request Opcodes (`Core → Host`):** `1 = IO_REQ_HTTP` (`GET`/`POST`, owners: `URLLoader`, `URLStream`, `Loader`, AVM1 `loadMovie`, `LoadVars`, `NetConnection`), `2 = IO_REQ_SOCK_CONNECT`, `3 = IO_REQ_SOCK_SEND`, `4 = IO_REQ_SOCK_CLOSE`, `5 = IO_REQ_LSO_LOAD`, `6 = IO_REQ_LSO_SAVE`, `7 = IO_REQ_EXT_CALL`, `8 = IO_REQ_NAV_URL`.
- **4 Response Opcodes (`Host → Core`):** `1 = IO_RESP_HTTP` (`statusCode`, `ok`, `finalUrl`, `body`), `2 = IO_RESP_SOCK_EVENT` (`1=connect, 2=data, 3=close, 4=error`), `3 = IO_RESP_LSO_DATA` (`found`, `solBytes`), `4 = IO_RESP_EXT_RESULT` (`ok`, `resultStr`).
- **Dual-Host Implementations:** Native Desktop C11 (`WinHTTP` + non-blocking `WinSock2` + local file resolution via `--base-dir` + `%LOCALAPPDATA%\CleverFlash\lso\*.sol`, zero external DLLs) and Browser WASM (`fetch()` + `WebSocket` + `localStorage` Base64 `.sol` + `window[fn]` `ExternalInterface`).

---

## 4. Deep Dive: Phase 6 Subsystems

### 4.1 Pure-CleverLang MP3 Layer III Decoder & Frame-Synced `SoundStreamBlock` (`src/media/mp3.clvr`, `audio.clvr`)
- **Full ISO/IEC 11172-3 & 13818-3 Layer III Decoder (`2,560` lines, `0 unsafe`):**
  - Pure BV-provable unsigned header helpers (`mp3VersionFromBits`, `mp3BitrateKbps`, `mp3SampleRateHz`, `mp3SamplesPerFrame`, `mp3FrameSizeBytes`) using division-free reduced ratios and Barrett `/ 49`.
  - Complete pipeline: ID3v2 skip, sync search + next-header lock, CRC skip, MPEG-1 (2 granules, `scfsi`) & MPEG-2/2.5 (1 granule, 9-bit `scalefac_compress`), persistent 512-byte main-data bit reservoir, all 9 sampling-rate long/short/mixed scalefactor band tables, all 32 `big_values` Huffman tables (`linbits` + sign bits) + `count1` quad tables A/B, exact `pow43` requantization, M/S & intensity joint-stereo (MPEG-1 + MPEG-2/2.5), short-block reordering, 8-butterfly antialias, 36-point/12-point IMDCT + overlap-add, odd-subband sign inversion, 32-band polyphase synthesis filterbank (32-pt DCT-II + ISO Table B.3 512-coeff window), and SWF `seekSamples` trimming.
  - Built-in spec-compliant MPEG-1 Layer III encoder (`mp3BuildTestToneFrame`, `mp3EncodePcmStereoFrames`, `mp3BuildTestChimeSwfMp3`) with real 32-band PQMF analysis, 36-pt forward MDCT, scalar quantization, and Huffman coding derived directly from `MP3_HUFF_TABS` (powers Demo `#5` and unit tests).
- **Independent `ffmpeg` Reference Verification (7/7 PASS, `0` failures):**

| MP3 Stream / Real SWF | Format / Bitrate / Mode | Correlation | RMS Error | Max Diff | Verified SNR vs `ffmpeg` |
| :--- | :--- | :---: | :---: | :---: | :---: |
| Reference Vector 1 | MPEG-1 44.1 kHz 128 kbps Joint Stereo | `1.000000` | `0.08 LSB` | `1` | **`103.2 dB`** |
| Reference Vector 2 | MPEG-1 44.1 kHz 64 kbps Intensity Stereo | `1.000000` | `0.06 LSB` | `1` | **`104.1 dB`** |
| Reference Vector 3 | MPEG-1 48 kHz 192 kbps Stereo | `1.000000` | `0.07 LSB` | `1` | **`104.4 dB`** |
| Reference Vector 4 | MPEG-2 22.05 kHz 64 kbps Joint Stereo | `1.000000` | `0.08 LSB` | `1` | **`102.9 dB`** |
| Reference Vector 5 | MPEG-2.5 11.025 kHz 16 kbps Mono | `1.000000` | `0.08 LSB` | `1` | **`104.7 dB`** |
| Reference Vector 6 | MPEG-2.5 8 kHz 16 kbps Mono | `1.000000` | `0.09 LSB` | `1` | **`103.6 dB`** |
| **Real SWF `scene-audio.swf`** (`DefineSound` tag 14) | MPEG-2.5 11.025 kHz 16 kbps Mono (858 frames, `seekSamples=1633`) | `1.000000` | `0.05 LSB` | `1` | **`98.2 dB`** *(exact `491,400` stereo frames)* |

- **Frame-Synced `SoundStreamBlock` (`src/media/audio.clvr`):** `decodeSwfSoundStreamBlock` and `SwfStreamPlayer` decode per-frame `SoundStreamBlock` (tag 19) payloads across `SOUND_FMT_MP3` (4-byte `[sampleCount: U16, seekSamples: I16]` prefix with persistent `Mp3DecoderState` reservoir/overlap across frames), `SOUND_FMT_ADPCM`, and raw 8/16-bit PCM, alongside `StartSound2` (tag 89) and `DefineButtonSound` (tag 17).

### 4.2 AMF0/AMF3, `.sol` LSO Persistence & `CFIO` v1 Networking (`src/net/amf.clvr`, `host_io.clvr`)
- **AMF0 & AMF3 (`1,679` lines):** Full wire codecs for all AMF0 (`0x00..0x11`, incl. `0x11` AVMPlus switch) and AMF3 (`0x00..0x11`) markers: exact 7+7+7+8-bit `U29`, string/object/traits reference tables, cyclic object graphs, sealed + dynamic traits, dense + associative arrays, `ByteArray`, `XML`/`XMLDocument`, `Date`, all 4 `Vector.<T>` specializations, and `Dictionary`.
- **Adobe `.sol` LSO & RPC:** `lsoEncodeSol` / `lsoDecodeSol` emit and parse genuine `"TCSO"` (`0x00BF`) AMF0/AMF3 Local Shared Objects for both AVM1 and AVM2 `SharedObject.getLocal()` / `flush()` / `clear()`. `amfBuildRpcBody` / `amfParseRpcBody` back `NetConnection.call()` + `Responder` callbacks. Wired directly into `ByteArray.writeObject()` / `readObject()`.
- *Self-test highlight:* `120 / 120` native C assertions passed (`0` failures) across U29 boundaries, cyclic AMF0/AMF3 graphs, `.sol` round-trips, RPC envelopes, and all 8 request / 4 response `CFIO` v1 kinds.

### 4.3 Multi-SWF `Loader` + `ApplicationDomain` & `--preview-symbols` (`src/runtime/{player,vm_bridge}.clvr`)
- **`ChildSwfSlot` Registry:** Supports up to **16 simultaneous child SWFs** (bounded within a strict **16 MiB** aggregate memory budget) loaded via AS3 `Loader.load()` (over `CFIO` v1 HTTP/file), `Loader.loadBytes()` (zero-I/O in-memory SWF `ByteArray` decode), or AVM1 `loadMovie()` / `MovieClipLoader.loadClip()`.
- Each child SWF receives isolated namespaced GPU IDs (`0x8000 + slotIdx * 0x0600`), renders its own DisplayList inside the host `Loader` / `MovieClip` transform, registers its ABC scripts and `SymbolClass` exports into `LoaderInfo.applicationDomain`, and supports `applicationDomain.getDefinition(name)` / `new ChildClass()` instantiation from parent scripts.
- **Library SWF Preview (`--preview-symbols` / `--fit-stage`):** Many real-world Flash asset SWFs (such as character/sprite asset libraries) have an empty root timeline and expose all art strictly via `SymbolClass` / `ExportAssets`. When `previewFlags` bit `0` is set and the root timeline has `0` placed nodes, CleverFlash automatically instantiates exported `DefineSprite`/`DefineShape` symbols onto the stage (and auto-centers/scales to fit when bit `1` `--fit-stage` is set).

### 4.4 `DefineScalingGrid` 9-Slice & Interactive `TextField` + HTML/CSS (`src/swf/scale9.clvr`, `src/vm/textfield.clvr`)
- **9-Slice Scaling (`scale9.clvr`):** Parses `DefineScalingGrid` (tag 78) and applies 3-zone axis remapping (`scale9MapAxis`, `compileShapeWithScale9`) directly on Loop-Blinn fill `[x, y, u, v]` and stroke `[x, y]` vertices—preserving `(u, v)` quadratic Bézier curve invariants, crisp 1:1 rounded corners, updated cover bounding boxes, and scaled `invFillMat` gradient matrices (handling degenerate small scales without inversion). Cached in dedicated GPU ID namespace `0xE000..0xE7FF`.
- **Interactive `TextField` + HTML/CSS `StyleSheet` (`textfield.clvr`):** Full `VmStyleSheet` CSS parser (`parseCSS`, `getStyle`, `setStyle`, `clear`, `styleNames`, camelCase + kebab-case lookup), Flash HTML parser (`<b>`/`<strong>`, `<i>`/`<em>`, `<u>`, `<font color/size/face>`, `<p align>`, `<br>`, `<a href>`, `<span class>`, `<li>`, named & numeric entities), full keyboard/mouse editor (`caretIndex`, `selectionBeginIndex`/`EndIndex`, Backspace/Delete/Enter/Arrows/Home/End/Ctrl+A/Shift+Select, `maxChars`, `restrict`, `displayAsPassword`, `Event.CHANGE`), and a bitmap-free built-in **8×12 Loop-Blinn vector stroke glyph compiler** covering all printable ASCII `32..126` (bold/italic/underline, selection highlight, border/background, blinking caret) so dynamic/input `TextField`s render sharply even when no embedded `DefineFont` is present.
- *Self-test highlight:* `87 / 87` native C assertions passed (`0` failures).

### 4.5 Full `BitmapData` Pixel/Vector Engine & 3D Geometry (`src/vm/bitmap_ops.clvr`, `geom3d.clvr`)
- **`BitmapData` (`2,251` lines):** Complete RGBA8 pixel/vector engine wired into both AVM1 and AVM2 (`23` AVM1 methods + full AVM2 API) with dirty-tracked GPU texture upload (`0xE800..0xEFFF`): `draw()` (pure-CleverLang Loop-Blinn `u² - v < 0` software rasterizer with solid/gradient fills, strokes, `SwfCxform`, and Porter-Duff SrcOver), `applyFilter()` (Blur, ColorMatrix, NxM Convolution, Glow/DropShadow), `perlinNoise()`, `noise()`, `floodFill()` (iterative BFS), `threshold()` (all 6 comparators), `hitTest()` (Point/Rectangle/BitmapData), `copyChannel()`, `merge()`, `colorTransform()`, `paletteMap()`, `scroll()`, `getColorBoundsRect()`, `compare()`, and `pixelDissolve()` (Galois LFSR).
- **`flash.geom` 3D Math (`812` lines, 100% of `flash.geom` `[x]`):** Complete `Vector3D`, `Matrix3D` (4×4 determinant, transpose, exact `invert` with singular check, `decompose`/`recompose` across `Orientation3D.{EULER_ANGLES,AXIS_ANGLE,QUATERNION}`, `pointAt`, `interpolate` LERP+SLERP, `transformVector`, `deltaTransformVector`, `perspectiveFieldOfViewLH`), `PerspectiveProjection`, and `Utils3D.{projectVector,projectVectors,pointTowards}` — verified `< 1e-9` error on `M * invert(M) == I` and `recompose(decompose(M)) == M` (including 180°, gimbal lock, and reflections).
- **AS3 `Graphics` Data API (`src/vm/graphics.clvr`):** Added `drawGraphicsData()`, `drawPath()`, `drawTriangles()`, `cubicCurveTo()`, and all 15 `flash.display` `Graphics*` / `IGraphics*` / `IDrawCommand` / `TriangleCulling` classes/interfaces.

---

## 5. Formal Verification: 142 / 142 Kernel-Verified SAT/LRAT BV Proofs (`src/proofs/laws.clvr`)

Expanded from **103 → 142** kernel-verified bit-vector formal safety laws (**+39 new laws** across Sections 16–19). All **142 / 142** laws are proven & manifest-verified (`clever prove` + `--verify build/clever_flash.proofs.json`) and randomized property-tested (`clever test src\proofs\laws.clvr --n 200` → **`220 / 220` ok, `0` failed, `0` untested**, including 78 std laws):

| Section | Subsystem | Laws | Key Proven Invariants |
| :---: | :--- | :---: | :--- |
| 1–11 | Core SWF, Arena, `Value64`, LRU, Stencil, LZMA1, Bitwise, ABC, Morph, DisplayList | 60 | Sign-extension, CXFORM clamp, handle injectivity, NaN-box forgery impossibility, LRU budget, 8-bit stencil + 126-level `clipDepth`, LZMA1 probs, AS shifts, ABC `u30`/`s24`, morph lerp |
| 12–15 | ADPCM/Mixer, Stage3D AGAL, WASM LEB128, GPU Filters/Blend/RegExp/XML | 43 | IMA step table monotonicity, AGAL bitfield bijections & gap rejection, WASM LEB128 thresholds, 0..4 filter pool bounds, BlendMode canon, ReDoS budget decrease, XML depth |
| **16** *(NEW)* | **MP3 Layer III Header & Frame Size (`src/media/mp3.clvr`)** | **11** | `mp3VersionFromBits` bounded/idempotent; `mp3SamplesPerFrame` (`1152`/`576`/`0`); `mp3BitrateKbps` strict index monotonicity & MPEG-2/2.5 equivalence; `mp3SampleRateHz` exact octave scaling; `mp3FrameSizeBytes` valid iff non-zero, strictly in `[24, 1441]`, `+1` padding exactness, bitrate monotonicity & ISO anchors |
| **17** *(NEW)* | **AMF0/AMF3 U29 & `CFIO` v1 Wire Safety (`src/net/*`)** | **12** | `amf3U29ByteCount` in `[1, 4]`, monotone, exact biconditional byte thresholds (`0x80`/`0x4000`/`0x200000`); `amf3MaskU29` bounded/idempotent; 7+7+7+8-bit U29 wire codec lossless round-trip; AMF0/AMF3 markers `<= 0x11`; `cfioIsValid{Req,Resp,Owner,SockEv}Kind` exact non-zero ranges |
| **18** *(NEW)* | **9-Slice `DefineScalingGrid` (`src/swf/scale9.clvr`)** | **9** | `scale9MapCoordU32` bounded `<= targetMax`; origin `0 → 0`; left corner exact `1:1`; right edge anchor & corner offset preservation; center-zone containment between corners; degenerate shrink clamp; corner/fallback & full 3-zone center-division monotonicity; identity scale exactness |
| **19** *(NEW)* | **Interactive `TextField` Caret & Selection (`src/vm/textfield.clvr`)** | **7** | `tfClampCaret` bounded `<= len`, preserves in-range, idempotent & bi-monotone; `tfNormSelStart`/`tfNormSelEnd` ordered (`start <= end <= len`), symmetric in `(a, b)`, collapsed/idempotent, exact span & select-all bounds |
| **Total** | **All 19 Formal Verification Sections** | **142** | **142/142 `proven (clever kernel) [bv]` · Manifest Verified · 220/220 Property Tests** |

---

## 6. Verified Showcase Demo `#5` & Real-World SWF Results

### 6.1 Showcase Demo `#5` (`cfGenerateDemoSwf(5)` — Phase 6 Full Showcase)
Verified end-to-end via compiled native C11 execution (6/6 demos `#0..#5` passing on `CFGR` v3, 28-byte `CFFR` v3, 121-byte `FrameTelemetry`):
- **Real MP3 Layer III Audio:** Embedded `DefineSound` (tag 14, `SOUND_FMT_MP3`, 523.25 Hz harmonic chime encoded by `mp3BuildTestChimeSwfMp3`) outputs **`2,940 B/frame`** interleaved stereo 16-bit PCM (`1,470` non-zero samples/frame).
- **9-Slice Scaling (`DefineScalingGrid` Tag 78):** Stretches a `120×64` rounded header pill `3.0×` horizontally with crisp 1:1 rounded corners (`scale9=1`).
- **Interactive `TextField` + HTML:** Renders HTML title (`<b>CleverFlash v0.4.0</b>`) and pre-focused input box initialized to `"Hero"`; injecting live character `'!'` updates geometry (`56 → 60` triangles) and fires AS3 `Event.CHANGE` trace **`tf_changed:Hero!`**.
- **Multi-SWF `Loader.loadBytes()` + `ApplicationDomain`:** Loads embedded `ChildSwfBin` (`DefineBinaryData` tag 20), increments `childSwfCount = 1`, resolves `ChildStar` via `contentLoaderInfo.applicationDomain.getDefinition("ChildStar")`, instantiates & renders it, and traces **`child_star=true`**.
- **AMF3, Persistent `.sol` LSO & `CFIO` v1 Networking:** `ByteArray` AMF3 round-trip traces **`amf3=AMF3:9001`**; `SharedObject.getLocal("cf_p6")` + `.flush()` + `URLLoader.load(...)` emit **`175 B` `CFIO` v1** containing **3 requests** (`IO_REQ_LSO_LOAD`, `IO_REQ_LSO_SAVE` with valid `0x00BF..TCSO` `.sol` payload, and `IO_REQ_HTTP`).
- **`BitmapData`, `Graphics.drawGraphicsData`, `Matrix3D` & `CFGR` v3 Filters:** Executes `perlinNoise` + `floodFill` + `draw` → GPU texture upload (`bmpTex=1`), `GraphicsSolidFill`/`GraphicsPath`/`GraphicsEndFill`, `Matrix3D.invert()` + `decompose()` tracing **`m3d=true:-10`**, plus `PlaceObject3` 3×3 **`ConvolutionFilter`** (`conv=1`) and **`GradientGlowFilter`** (`gradGlow=1`).

### 6.2 Final Verified Artifacts, Desktop D3D11 & Real-World SWF Assets (v0.4.0)

**Final Verified v0.4.0 Binaries & Purity:**
- `dist/clever_flash.exe`: **`3,900.0 KB`** (`3,993,600 B`, `-Wall -Wextra -Werror`, `0` external DLLs; Windows built-in `d3d11`, `dxgi`, `windowscodecs`, `winmm`, `winhttp`, `ws2_32`, dynamic `d3dcompiler_47.dll`)
- `dist/clever_flash.wasm`: **`2,360.3 KB`** (`2,416,991 B`, `0` external imports — WASM import section absent)
- Source purity across all `41` `.clvr` modules (`59,506` lines, `2,164` functions): **`0` `unsafe`**, **`0` `extern`**, **`caps = []`**
- Persistent `.sol` disk LSO verified: `%LOCALAPPDATA%\CleverFlash\lso\cf_p6.sol` (`37 B`, header `00 BF 00 00 00 1F 54 43 53 4F` = Adobe `"TCSO"`).

| SWF Target | Mode / Test | Verified v0.4.0 Desktop D3D11 Results |
| :--- | :--- | :--- |
| **Demo `#5` (Phase 6 Full)** | `--demo 5 --type "!!" --offline` | `9` draws · `1,209` tris · `3` filters · `44,100 B` decoded MP3 PCM · `childSwfCount=1` · `ioOut=175 B` (`http=1 lsoLoad=1 lsoSave=1`) · traces `child_star=true`, `amf3=AMF3:9001`, `m3d=true:-10`, `tf_changed:Hero!!` |
| **`large-avm2-app.swf`** (2.17 MB MMO) | `--frames 15 --offline` | Full complex multi-SWF login UI incl. 9-slice buttons (`Play`, `New`, `Notes`, `Close`): `185` nodes · `90` draws · `43,294` tris · `11,590` curves · `9` filters · `21,785` AVM2 ops · **`ioOut=197 B` (`lsoLoad=4 lsoSave=1`)** |
| **`child-loader.swf`** (CWS v25) | `--frames 5 --offline` | All 3 `[child-loader]` traces · **`ioOut=133 B` (`http=1` live `URLLoader` request)** · `0.58 ms/f` steady CPU |
| **`scene-audio.swf`** (Complex Map SWF w/ MP3) | `--frames 15 --offline` | `868` nodes · `381` draws · `32,429` tris · `13,703` curves · `15` filters · `0.44 ms/f` steady CPU; `89,241 B` MP3 `DefineSound` verified **`98.2 dB` SNR** vs `ffmpeg` (`491,400` exact stereo frames) |
| **`classes/M/character-asset.swf`** | `--preview-symbols` | 27 exported symbols · `238` nodes · `108` draws · `11,058` tris · `1,853` curves · `7` filters · `0.43 ms/f` |
| **`items/daggers/prop-asset.swf`** | `--preview-symbols` | Auto-centered steampunk bayonet gun · `10,301` tris · `1,657` curves · `0.08 ms/f` |
| **`items/bows/PaintballGun.swf`** | `--preview-symbols` | Auto-centered paintball gun · `5` draws · `2,531` tris · `307` curves · `0.05 ms/f` |
| **`items/maces/ChaosDragonMace1.swf`** | `--preview-symbols` | Auto-centered purple/crimson dragon mace |
| **`items/helms/albedohornedlocks.swf`** | `--preview-symbols` | `65` nodes · `24` draws · `1,909` tris · `371` curves · `0.24 ms/f` |
| **`items/swords/1DemonicSingularitySword.swf`** | `--fit-stage` | Full starfield katana centered · `127` nodes · `43` draws · `20` filters · `4,038` tris · `0.51 ms/f` |

### 6.3 Live Chromium WebGL2 + Browser `CFIO` + V8 JIT Verification (v0.4.0)
Verified live in Chromium (`http://127.0.0.1:8792/web/`) with **0 console/page errors**:
- **Demo `#5` Live WebGL2:** **`120 FPS`**, `WASM Heap 5.75 MB`, `LRU 64.2 KB`, `Core v0.4.0`, `Filters: 3`, `Audio Ch: 1`, `Child SWFs: 1`, `Host I/O: 0 (3)`, visible 9-slice `"CleverFlash v0.4.0"` header, live keyboard typing updating `"Hero|"` → `"Hero!!|"` (`tf_changed:Hero!`, `tf_changed:Hero!!`), visible procedural `BitmapData` Perlin/floodFill square, `Graphics.drawGraphicsData` triangle, 2 `Loader.loadBytes` golden `ChildStar`s, `ConvolutionFilter` ring, and `GradientGlowFilter` star.
- **Live V8 ABC → WASM 1.0 JIT (`LIVE V8: 3/3 BIT-EXACT`):** `fibLoop(30) = 832040` (`292 ns/call`), `fibBitwiseStress(50) = -327985956` (`1438 ns/call`), `switchBitwiseEval(2,17,5) = 9` (`28 ns/call`), plus Demo `#4` Stage3D regression check clean (`0` errors).

---

## 7. Remaining Phase 7 Long-Tail Roadmap

The following specialized / legacy surfaces remain intentionally scoped beyond v0.4.0:
1. **Video & Legacy Audio Codecs:** Sorenson Spark (H.263), On2 VP6/VP6A, H.264/AVC video decoders + FLV/`NetStream`; Nellymoser, Speex, and AAC audio decoders.
2. **FTE / TLF Typography:** `DefineFont4` (CFF/OpenType) and `flash.text.engine.*` (32 classes).
3. **Platform / Hardware / AIR Surfaces:** `flash.net.drm.*`, `Camera`/`Microphone`, `flash.sensors.*`, `flash.printing.*`, `flash.sampler.*`/`flash.profiler.*`, `flash.globalization.*`, `flash.concurrent.*`/`Worker`, Pixel Bender `Shader`/`ShaderFilter`, and legacy `flash.xml.XMLNodeType`.
4. **Optional Native Codegen:** Native x64/arm64 backend alongside the existing AVM2 ABC → WebAssembly 1.0 JIT.
