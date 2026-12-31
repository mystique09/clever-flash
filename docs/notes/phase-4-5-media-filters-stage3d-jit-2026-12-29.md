# CleverFlash v0.3.0 — Phase 4 & 5: Media, GPU Filters, BlendModes, E4X/RegExp, Stage3D AGAL & ABC→WASM JIT

**Date:** 2026-12-29  
**Release:** **CleverFlash v0.3.0** (`cfVersion() = 0x00000300`)  
**Project:** `F:\Dev\clever-flash`  
**Toolchain:** CleverLang `0.4.3`, `clang 23.1.3`, `zig 0.15.1` (`wasm32-freestanding`), zero Rust, zero Node.js, zero external DLLs.

---

## 1. Executive Summary

CleverFlash v0.3.0 completes **Phases 4 and 5** on top of the v0.2.0 Loop-Blinn renderer and dual AVM1/AVM2 virtual machines. Every core subsystem remains **100% pure CleverLang** (`0 unsafe`, `0 extern`, `caps = []`), verified at **`1,763` functions** across **34 `.clvr` modules (`41,826` lines)** with **`103 / 103` kernel-verified SAT/LRAT bit-vector formal proofs** and **`181 / 181` property tests passing**.

What landed in v0.3.0:
- **SWF Media Engine (`src/media/`):** 2/3/4/5-bit mono/stereo IMA-ADPCM decoder + 4-bit encoder, raw 8/16-bit PCM decoder, MP3 sync/`SeekSamples` header parser, a 32-channel 44.1 kHz stereo software PCM mixer with fixed-point resampling and soft-clipping, and a Screen Video v1 (`codecId == 3`) keyframe/delta-interframe decoder.
- **GPU Filters & 14 BlendModes (`CFGR` v2):** All 8 `PlaceObject3` `FILTERLIST` types normalized to 5 GPU filter passes (DropShadow, Blur, Glow, Bevel, 4×5 ColorMatrix) with a 4-level pooled offscreen 4× MSAA render-target stack, plus all 14 Flash BlendModes.
- **E4X XML/XMLList & Bounded NFA RegExp (`src/vm/{xml,regexp}.clvr`):** Flat-arena XML parser and E4X query engine wired into AVM1 `XML`/`XMLNode`, AVM2 `XML`/`XMLList`, and E4X opcodes (`getdescendants`, `esc_xelem`, `esc_xattr`, `checkfilter`); plus a bytecode NFA RegExp compiler with ReDoS step-budget guards wired into AVM2 `RegExp` and `String.{match,replace,search,split}`.
- **AVM1 Interactive Actions:** Live `DefineButton`/`DefineButton2` `BUTTONCONDACTION` (`rollOver`/`rollOut`/`press`/`release`) and `PlaceObject2/3` `CLIPACTIONS` (`Load`/`EnterFrame`/`Unload`/`Mouse`/`Key`) execution.
- **Stage3D & AGAL v1/v2 Dual Transpiler (`src/stage3d/`):** Full parser, disassembler, and dual transpiler covering all **42 active AGAL v1/v2 opcodes** to both **Direct3D 11 HLSL 5.0** (5/5 compiled cleanly via `d3dcompiler_47.dll`) and **WebGL2 GLSL ES 3.00**, paired with a flat-arena `Context3D` state machine (`CF3D` v1) and 16 new Stage3D AVM2 classes (**176** registered native classes total).
- **AVM2 ABC → WebAssembly 1.0 Binary JIT (`src/jit/`):** Spec-compliant WebAssembly 1.0 binary emitter, structural validator, and CFG-lowering ABC compiler verified compiling **`572 / 572`** eligible real-world methods on `large-avm2-app.swf` and **`21 / 21`** on `child-loader.swf`, with bit-exact V8 `WebAssembly.Instance` execution against the AVM2 interpreter.
- **Showcase Demo `#4`:** One real SWF v10 binary combining `PlaceObject3` Glow/DropShadow/Blur/ColorMatrix filters, `add`/`screen`/`multiply` blends, embedded 4-bit IMA-ADPCM stereo audio, E4X + RegExp traces, and a live rotating Stage3D AGAL 3D cube.

See the item-by-item Ruffle-aligned compatibility matrix in [avm1-avm2-api-roadmap-2026-12-29.md](./avm1-avm2-api-roadmap-2026-12-29.md).

---

## 2. Architecture & Module Inventory

CleverFlash keeps an acyclic import DAG across all 34 modules so both the native C11 desktop target and freestanding `wasm32` target build from one source tree:

```text
core ──▶ swf ──▶ render / vm / media / stage3d ──▶ avm1 / avm2 ──▶ jit ──▶ runtime ──▶ clever_flash.clvr
```

### Complete `src/` Module Inventory (`34` files, `41,826` lines, `1,763` functions, `0 unsafe`, `0 extern`, `caps = []`)

| Directory | Files | Lines | Responsibility |
| :--- | :--- | :---: | :--- |
| `src/core/` | `arena.clvr` | 292 | Generational handles, NaN-boxed `Value64`, LRU budget model, 8-bit stencil protocol, `Affine2D` & `SwfCxform` |
| `src/swf/` | `bits`, `lzma`, `bitmap`, `shape`, `font_text`, `morph`, `tags`, `package_codec` | 4,478 | `FWS`/`CWS`/`ZWS` LZMA1, shapes/fonts/texts/morphs/bitmaps, `PlaceObject3` filters & blends, O(1) 19-slot `CFSW` v3 |
| `src/render/` | `cmdbuf.clvr` | 242 | Shared binary `CFGR` v2 GPU command buffer (`CMD_SET_BLEND`, `CMD_FILTER_BEGIN/END`, `CMD_STAGE3D_STREAM`) |
| `src/media/` *(NEW)* | `adpcm.clvr`, `audio.clvr`, `video.clvr` | 1,834 | 2/3/4/5-bit IMA-ADPCM, raw PCM, MP3 header info, 32-ch 44.1 kHz stereo PCM mixer, Screen Video v1 (`codecId==3`) |
| `src/vm/` | `heap`, `coerce`, `graphics`, `builtins_core`, `xml` *(NEW)*, `regexp` *(NEW)* | 6,862 | Shared flat-arena GC heap, Loop-Blinn `Graphics`, `ByteArray`, flat-arena E4X XML DOM, NFA RegExp compiler/VM |
| `src/stage3d/` *(NEW)* | `agal.clvr`, `context3d.clvr` | 2,688 | AGAL v1/v2 binary parser/disassembler → HLSL 5.0 + GLSL ES 3.00 transpiler, `Context3D` arenas & `CF3D` v1 codec |
| `src/avm1/` | `builtins.clvr`, `vm.clvr` | 5,882 | 100/100 AVM1 opcodes, 26 classes/singletons (219 native methods), `XML`/`XMLNode`/`Sound`, `BUTTONCONDACTION`/`CLIPACTIONS` |
| `src/avm2/` | `abc.clvr`, `builtins.clvr`, `vm.clvr` | 9,280 | Lazy ABC 46.16/47.16 parser, 168 opcodes, 176 native classes (incl. E4X, `RegExp`, `flash.media`, `flash.filters`, `flash.display3D.*`) |
| `src/jit/` *(NEW)* | `wasm_emit.clvr`, `abc_to_wasm.clvr` | 2,569 | WebAssembly 1.0 binary emitter & structural validator, CFG-lowering AVM2 ABC → `.wasm` JIT compiler |
| `src/runtime/` | `display.clvr`, `player.clvr`, `vm_bridge.clvr` | 4,677 | DisplayList arena, LRU GPU cache, persistent audio mixer, `CFVM` v2 delta codec, `CFFR` v2 & 113-byte telemetry |
| `src/proofs/` | `laws.clvr` | 1,058 | 103 kernel-verified SAT/LRAT bit-vector formal safety laws (Sections 1–15) |
| `src/` (root) | `clever_flash.clvr`, `test_swf.clvr` | 1,964 | Public C/WASM ABI (`cfVersion`, `cfGenerateDemoSwf`, `cfLoadSwf`, `cfStepFrame`, `cfJitCompileDemo`, `cfJitScanSwf`) & Demos `#0..#4` |

Verified cleanly via:
- `clever check src\clever_flash.clvr` → `ok: 1763 functions, 84 laws` (`0` errors)
- `clever check src\proofs\laws.clvr` → `ok: 492 functions, 181 laws` (`0` errors)

---

## 3. Binary Wire Formats (Shared Byte-for-Byte Across Desktop D3D11 & Browser WebGL2)

### 3.1 `CFSW` v3 Metadata Directory (`src/swf/package_codec.clvr`)
- **208-byte fixed header:** 56-byte movie header (`"CFSW"`, version `3`, compression, SWF version, `isAvm2`, frameRate, frameCount, stage rect, bgColor, fileAttrs, jpegTables span) + **19 directory slots** (`8 B` each: `(offset: u32, countOrLen: u32)`).
- Slots `0..12` match `CFSW` v2 (`shapes`, `bitmaps`, `fonts`, `texts`, `editTexts`, `morphs`, `buttons`, `binaryData`, `avm1Spans`, `avm2Spans`, `symbols`, `spriteIndex`, `rootTimeline`).
- Slots `13..18` add O(1) indexed media spans: `sounds` (`18 B`), `startSounds` (`22 B`), `streamHeads` (`21 B`), `streamBlocks` (`20 B`), `videoStreams` (`18 B`), and `videoFrames` (`24 B`).
- `SwfTimelineOp` adds `flags2` (`bit0 = hasFilters`, `bit1 = hasBlendMode`), omitting filter and blend bytes whenever absent.

### 3.2 `CFGR` v2 GPU Command Buffer (`src/render/cmdbuf.clvr`)
Header: `"CFGR"` (`0x52474643` LE) | `version = 2` (`u16`) | `reserved = 0` (`u16`) | `stageMinX, stageMinY, stageW, stageH` (`4 × f32`).

Opcodes `1..8` (`CLEAR`, `UPLOAD_TEX_RGBA`, `UPLOAD_TEX_JPEG`, `EVICT_TEX`, `UPLOAD_SHAPE`, `EVICT_SHAPE`, `DRAW_SHAPE`, `CLIP_POP`) and `0xFF` (`END`) remain unchanged from v1. Four new v2 opcodes add blend modes, pooled offscreen filters, and Stage3D:

| Opcode | Name | Wire Payload |
| :---: | :--- | :--- |
| `9` | `CMD_SET_BLEND` | `blendMode: u8` (`0/1=normal, 2=layer, 3=multiply, 4=screen, 5=lighten, 6=darken, 7=difference, 8=add, 9=subtract, 10=invert, 11=alpha, 12=erase, 13=overlay, 14=hardlight`) |
| `10` | `CMD_FILTER_BEGIN` | `filterCount: u8` (`1..8`); pushes a pooled 4× MSAA offscreen render target (max nesting depth `4`) |
| `11` | `CMD_FILTER_END` | `filterCount: u8`, then `N` records: `kind: u8` (`0=DropShadow, 1=Blur, 2=Glow, 3=Bevel, 4=ColorMatrix`), `r,g,b,a: 4×u8`, `blurX,blurY,strength,distance,angleRad: 5×f32`, `passes: u8 (1..3)`, `flags: u8` (`bit0=inner, bit1=knockout, bit2=compositeSource`), plus `20×f32` (`80 B`) when `kind == 4` |
| `12` | `CMD_STAGE3D_STREAM` | `streamLen: u32`, followed by raw `CF3D` v1 bytes (emitted before 2D DisplayList so Stage3D composites behind 2D vector art per Adobe Flash spec) |

### 3.3 `CF3D` v1 Stage3D Command Stream (`src/stage3d/context3d.clvr`)
Header (`21 B`): `"CF3D"` (`0x44334643` LE) | `version = 1` (`u16`) | `reserved = 0` (`u16`) | `backBufW` (`u32`) | `backBufH` (`u32`) | `antiAlias` (`u32`) | `enableDepth` (`u8`).

Commands:
- `1 = S3D_CMD_UPLOAD_VB` (`handle, numVerts, data32PerVert, floatCount, floats`)
- `2 = S3D_CMD_UPLOAD_IB` (`handle, numIndices, u16[]`)
- `3 = S3D_CMD_UPLOAD_TEX` (`handle, width, height, format, rgbaBytes`)
- `4 = S3D_CMD_UPLOAD_PROG` (`handle, vsVersion, fsVersion`, `u32`-length-prefixed `vsHlsl`, `fsHlsl`, `vsGlsl`, `fsGlsl`)
- `5 = S3D_CMD_CLEAR` (`r,g,b,a,depth: 5×f32`, `stencil: u32`, `mask: u8`)
- `6 = S3D_CMD_DRAW` (`programHandle, ibHandle, firstIndex, numTriangles`, depth/cull/blend/scissor state, 8 attr bindings, 8 texture slots, `vcSnapshot[512×f32]`, `fcSnapshot[112×f32]`)
- `0xFF = S3D_CMD_END`

### 3.4 `CFFR` v2 Frame Envelope & 113-Byte Telemetry (`src/runtime/player.clvr`)
- **`CFFR` v2 Header (`24` bytes):**
  `"CFFR"` (`4 B`) | `nextStateLen` (`u32`) | `cmdBufLen` (`u32`) | `telLen` (`u32`) | `traceLen` (`u32`) | `audioLen` (`u32`)
- **Payloads:** `nextState` (`CFST` containing `CFVM` v2 delta state + persistent audio channels) | `cmdBuf` (`CFGR` v2) | `tel` (**`113` bytes**) | `traceUtf8` | `audioPcmStereoI16` (44,100 Hz interleaved stereo 16-bit signed LE PCM; **`0` bytes** when silent).
- **`FrameTelemetry` (`113` bytes):** Bytes `0..100` remain identical to v0.2.0; bytes `101..112` append three `u32` counters:
  - `@101`: `audioActiveChannels` (`u32`)
  - `@105`: `filterPassCount` (`u32`)
  - `@109`: `stage3dDrawCalls` (`u32`)

### 3.5 `CFJT` & `CFJS` JIT Export Envelopes (`src/clever_flash.clvr`)
- **`cfJitCompileDemo(demoId: U32)` → `CFJT` (`32 B` fixed header + payloads):**
  `"CFJT"` (`4 B`) | `blockCount` (`u32`) | `abcOpCount` (`u32`) | `paramCount` (`u32`) | `interpRefF64Bits` (`u64`) | `wasmLen` (`u32`) | `nameLen` (`u32`) | `nameUtf8` | `wasmBytes`
- **`cfJitScanSwf(metaBytes, swfBody)` → `CFJS` (`24 B` fixed header + sample `.wasm`):**
  `"CFJS"` (`4 B`) | `totalMethods` (`u32`) | `eligibleMethods` (`u32`) | `compiledOk` (`u32`) | `totalWasmBytes` (`u32`) | `sampleWasmLen` (`u32`) | `sampleWasmBytes`

---

## 4. Deep Dive: The 4 New Phase 4–5 Subsystems

### 4.1 SWF Media Engine (`src/media/adpcm.clvr`, `audio.clvr`, `video.clvr`)
- **IMA-ADPCM & Raw PCM (`adpcm.clvr`):** Full 89-entry IMA step table (`7..32767`) and all four Adobe SWF 2/3/4/5-bit step-index adjustment tables. Decodes mono and stereo 4,096-sample packets (`decodeSwfAdpcm`), encodes 4-bit mono/stereo SWF ADPCM (`adpcmEncodeMono4Bit`, `adpcmEncodeStereo4Bit`), decodes 8-bit unsigned and 16-bit LE/BE PCM (`decodeSwfPcm`), and scans MPEG-1/2/2.5 Layer I–III frame headers plus SWF `SeekSamples` (`parseMp3HeaderInfo`).
  - *Self-test highlights:* 4-bit mono ADPCM round-trip achieved `39.7 dB` SNR across multi-packet boundaries; 4-bit stereo achieved `42.0 dB` L / `36.4 dB` R; 2-bit, 3-bit, and 5-bit vectors matched sample-for-sample.
- **32-Channel Stereo Software PCM Mixer (`audio.clvr`):** Parses `DefineSound` (tag 14), `StartSound` (tag 15 + `SOUNDINFO` inPoint/outPoint/loops/envelopes/`SyncStop`/`SyncNoMultiple`), and `SoundStreamHead[2]` (tags 18/45). Mixes up to 32 simultaneous channels at 44,100 Hz using 48.16 fixed-point linear resampling across `5512 / 11025 / 22050 / 44100 Hz`, full Flash `SoundTransform` matrix (`volume`, `pan`, `leftToLeft/L2R/R2L/R2R`), linearly interpolated `SwfSoundEnvelopePoint` ramps, and C1-smooth soft-clipping (`mixerSoftClip`, bit-transparent for `|x| <= 0.85`). Active channel cursors persist in `PlayerState` across `cfStepFrame` calls and drive Desktop `winmm` `waveOut` and Browser Web Audio API playback.
- **Screen Video v1 Decoder (`video.clvr`):** Parses `DefineVideoStream` (tag 60) and `VideoFrame` (tag 61), decodes `SCREENVIDEOPACKET` headers (`blockWidth`, `blockHeight`, `imageWidth`, `imageHeight`), inflates bottom-up zlib BGR24 tiles into a persistent top-down RGBA8 framebuffer, and preserves unchanged `DataSize == 0` delta interframe tiles (`ensureVideoUploaded` uploads dirty frames as `CMD_UPLOAD_TEX_RGBA` + 2-triangle quad).
  - *Self-test highlight:* `40×20` video with `16×16` partial edge tiles verified `800 / 800` RGBA8 pixels exact across keyframe (`6/6` tiles updated) and delta interframe (`1/6` updated, `5/6` skipped).

### 4.2 E4X XML/XMLList & Bounded NFA RegExp (`src/vm/xml.clvr`, `src/vm/regexp.clvr`)
- **Flat-Arena XML & E4X Engine (`xml.clvr`):** `VmXmlStore` stores nodes (`ELEMENT`, `TEXT`, `COMMENT`, `PI`, `ATTR`) in a flat arena bounded at `XML_MAX_DEPTH = 128` and `XML_MAX_NODES = 262,144`. Parses UTF-8 BOM, `<?xml ...?>`, `<!DOCTYPE ...>` (including internal DTD subsets), comments, `<![CDATA[...]]>`, lexical `xmlns` / `xmlns:prefix` scoping, and named/decimal/hex entities, with structured errors on malformed or mismatched tags. Exposes E4X child/attribute/descendant (`..`) queries, mutations (`appendChild`, `prependChild`, `removeChildAt`, `setChildText`, `cloneNode`), `esc_xelem` (`0x71`), `esc_xattr` (`0x72`), `checkfilter` (`0x78`), and `toString`/`toXMLString`. Wired into AVM1 `XML`/`XMLNode`, AVM2 `XML`/`XMLList`, and `flash.xml.{XMLDocument,XMLNode}`.
- **NFA RegExp Compiler & ReDoS-Bounded VM (`regexp.clvr`):** Compiles ActionScript 3 regular expressions (`g`, `i`, `m`, `s`, `x` flags; character classes `[a-z0-9_-]` & `[^...]`; `\d\D\w\W\s\S`, `\xHH`, `\uHHHH`; anchors `^ $ \b \B`; greedy and lazy quantifiers `* + ? {n,m}`; up to 16 capturing groups and `\1..\16` backreferences) into flat bytecode (`RX_LIT` .. `RX_CLEAR_GROUP`). A deterministic `stepBudget` (`RX_DEFAULT_BUDGET = 200,000`) and zero-length loop progress guard (`RX_MARK_POS`/`RX_CHECK_PROGRESS`) stop catastrophic ReDoS patterns such as `(a+)+b` cleanly. Wired into AVM2 `RegExp.{test,exec}` and `String.{match,replace,search,split}` (including `$1..$16`, `$$`, `$&`, ``$` ``, `$'`).
  - *Self-test highlight:* `110 / 110` assertions passed (`59` XML + `51` RegExp, including XML protocol packet round-trips and ReDoS termination).

### 4.3 Stage3D AGAL v1/v2 Dual Shader Transpiler & `Context3D` (`src/stage3d/agal.clvr`, `context3d.clvr`)
- **AGAL v1/v2 Parser & Dual Transpiler (`agal.clvr`):** Decodes 7-byte AGAL headers (`0xA0`, version `1`/`2`, `0xA1`, vertex/fragment) and 24-byte instruction streams covering all **42 active opcodes** across `0x00..0x2D` (`mov` through `eif`, `ted`, `kil`, `tex`, `sge`, `slt`, `sgn`, `seq`, `sne`), while validating and rejecting the reserved gap `0x22..0x25`, mismatched `ife`/`els`/`eif` nesting, fragment-only ops in vertex shaders, v2-only ops in v1 shaders, and out-of-bounds register indices. Supports all 7 register files (`va`, `vc`/`fc`, `vt`/`ft`, `op`/`oc`, `v`, `fs`, `iid`/`od`), write masks, 8-bit swizzles, clamped indirect constant indexing (`vc[va0.x+3]`), and sampler flags (`2d`/`cube`/`3d`, `dxt1`/`dxt5`, wrap, filter, mipmap, signed 1/8-unit `lodBias`).
  - **`agalToHlsl(raw)`** emits compilable Direct3D 11 HLSL 5.0 (`vs_5_0` / `ps_5_0`, `cbuffer AgalCB`, `TEXCOORD0..7`, `Texture2D/Cube/3D` + `SamplerState`, `clip()`, `SV_InstanceID`, `SV_Depth`).
  - **`agalToGlslEs3(raw)`** emits compilable WebGL2 GLSL ES 3.00 (`#version 300 es`, `layout(location=N) in vec4 vaN`, `uniform vec4 vc/fc`, `sampler2D/Cube/3D`, `discard`, `gl_FragDepth`).
  - **Direct3D 11 `d3dcompiler_47.dll` (`D3DCompile`) verification:** **5 / 5 PASS** (`0` errors, `0` warnings) — DemoCube VS (`872 B` DXBC), DemoCube FS (`524 B`), TexturedCube FS (`648 B`), Stress44 VS AGAL v2 (`1,392 B`), and Stress17 FS AGAL v2 (`1,352 B`).
- **`Context3D` State Machine (`context3d.clvr`):** Flat arenas for `VertexBuffer3D`, `IndexBuffer3D`, `Texture`, and `Program3D` (auto-transpiling raw AGAL to both HLSL 5.0 and GLSL ES 3.00 on `upload`), `vc` (`128×4`) and `fc` (`28×4`) constant banks, depth/cull/blend/scissor state, dirty-tracking uploads, and `s3dEncodeCmds`/`s3dPresent` emitting compact `CF3D` v1 streams (`4,479 B` on initial upload frame, `22 B` when clean).

### 4.4 AVM2 ABC → WebAssembly 1.0 Binary JIT (`src/jit/wasm_emit.clvr`, `abc_to_wasm.clvr`)
- **WebAssembly 1.0 Emitter & Structural Validator (`wasm_emit.clvr`):** Emits canonical unsigned/signed LEB128 (`1..5` bytes for `u32`/`i32`, `1..10` bytes for `i64`), IEEE-754 `f64` constants, Type/Function/Export/Code sections, and control/local/numeric/bitwise opcodes, verified by an embedded `wasmValidateBinary` pass checking magic/version, strictly ascending section IDs, LEB128 boundaries, and balanced block/loop/if nesting.
- **Arbitrary CFG Lowering Compiler (`abc_to_wasm.clvr`):**
  1. `jitAnalyzeMethod(swfBody, abc, methodIdx)` validates method flags, numeric/bool/void signatures, exception-free bodies, dead `getlocal_0; pushscope` prologues, branch/switch target alignment, and BFS cross-block operand stack height consistency.
  2. Reachable basic blocks lower into a structured WASM `loop` + nested `block`s + `br_table` dispatcher, using direct forward `br`/`br_if` shortcuts and O(1) native WASM `br_table` lowering for ABC `lookupswitch`.
  3. Flat `f64` stack-slot locals keep WASM evaluation stack height `0` at every block boundary while emitting native `i32` WASM ops for `*_i`, bitwise, and shift instructions via a trap-free, bit-exact ECMA-262 `$_to_i32` helper (`i32.trunc_f64_s/u` fast paths + `i64.reinterpret_f64` fallback for `NaN`, `±Inf`, and `|x| >= 2^32`) and an IEEE-754 `$_f64_mod` helper.
  4. Each compiled method exports `"run"` `(param p0..p{K-1} f64) (result f64)` ready for direct `WebAssembly.instantiate()` in any browser or WASM runtime.

---

## 5. Formal Verification: 103 / 103 Kernel-Verified SAT/LRAT BV Proofs (`src/proofs/laws.clvr`)

All **103** CleverFlash safety laws are proven by CleverLang's SAT/LRAT kernel (`clever prove` + `--verify`), confirmed non-vacuous (`clever laws --vacuity`), and randomized property-tested (`clever test --n 200` → **`181 / 181` ok, `0` failed, `0` untested**, including 78 std laws):

| Section | Subsystem | Laws | Key Proven Invariants |
| :---: | :--- | :---: | :--- |
| 1 | SWF Sign-Extension & Saturated Arithmetic | 6 | `satSubU32/U64 <= a`; 0/1/8/16-bit sign-extension exactness & idempotence |
| 2 | Color Packing & CXFORM Fixed-Point Clamping | 5 | RGBA8 round-trip; `clampU8U32` preservation & saturation; CXFORM identity/zero-mul |
| 3 | Flat-Arena Generational Handle Packing | 2 | `packHandle(idx, gen)` round-trip & injectivity |
| 4 | NaN-Boxed `Value64` Type-Tag Soundness | 9 | No 64-bit float/NaN can ever forge a VM handle; tag round-trips & disjointness |
| 5 | Bounded LRU Byte-Budget Invariants | 4 | Admitted usage never exceeds `limit`; exact eviction frees required room |
| 6 | Hardware 8-Bit Stencil + Nested `clipDepth` | 6 | Parity involution; clip-bit isolation across 126 levels; atomic union push & pop |
| 7 | LZMA1 Range-Decoder Probability & Norm | 5 | Probabilities stay in `[1, 2047]` & monotone; shift-left-8 no-wrap; bound `<= range` |
| 8 | ActionScript Bitwise / Shift-Masking | 6 | `s & 31 < 32` (trap-free); XOR involution; De Morgan; lattice absorption & bounds |
| 9 | ABC LEB128 `u30` / `s24` Wire Equivalence | 4 | `u30 <= 0x3FFFFFFF`; `s24` sign-extension bit-exact with 3-byte wire formula |
| 10 | VM Property Flags, Closure Tags & `Value64` | 7 | `DontEnum`/`DontDelete`/`ReadOnly` orthogonality; closure kinds; NaN idempotence |
| 11 | DisplayList, SWF Tag Header & Morph Ratio | 6 | Fixed-point morph lerp endpoints/bounds/monotonicity; 16-bit tag header bijection; overflow-free midpoint |
| **12** *(NEW)* | **SWF ADPCM & Audio Mixer Safety** | **11** | `adpcmClampIndex <= 88` (idempotent/monotone); 89-entry IMA step table `[7, 32767]` monotone; `swfSoundRateHz` in `{5512,11025,22050,44100}`; I16 PCM saturation sign-preserving; fixed-point resampling octave monotonicity |
| **13** *(NEW)* | **Stage3D AGAL v1/v2 Bitfield Bijections** | **12** | `agalPackDest`, `agalPackSrcDirect`, `agalPackSrcIndirect` (bit-63 disjoint), 8-field `agalPackSampler` + signed 8-bit `lodBias`, 4-lane `agalSwizzle` bijections; opcode validator rejects reserved gap `0x22..0x25` |
| **14** *(NEW)* | **WebAssembly 1.0 LEB128 Emitter Bounds** | **9** | `wasmUlebByteCount(v)` in `[1, 5]`, monotone, all 5 exact biconditional byte thresholds (`0x80`..`0x10000000`), canonical 5th byte `(b4 & 0xF0) == 0` lossless reassembly, strictly ascending section IDs & disjoint value/block types |
| **15** *(NEW)* | **GPU Filter Stack, BlendMode, RegExp & XML** | **11** | `0..4` offscreen filter stack push/pop bounds & `< 4` pool slot index; BlendMode canonicalization into `1..14`; ReDoS step-budget strict decrease toward `0` & 5 orthogonal flag masks; XML `0..128` depth & disjoint node kinds `1..5` |
| **Total** | **All 15 Formal Verification Sections** | **103** | **103/103 `proven (clever kernel) [bv]` · Manifest Verified · 181/181 Property Tests** |

---

## 6. Verified Real-SWF, Showcase & JIT Results

### 6.1 Built-in Showcase SWFs (`cfGenerateDemoSwf(0..4)`)
- **Demos `#0..#3`** (5-frame core regression check): Valid `CFGR` v2 command buffers, 113-byte telemetry, `0` audio bytes when silent, exact AVM1 (`#2`) & AVM2 (`#3`) `trace()` output preserved with zero regressions.
- **Demo `#4` (`Phase 4–5 Showcase`, `64,976 B` SWF v10, 5-frame verification):**
  - **GPU Filters & BlendModes:** `8` blend switches/frame (`add`, `screen`, `multiply`), `4` `CMD_FILTER_BEGIN` / `4` `CMD_FILTER_END` pairs/frame (Blur, DropShadow, Glow, 4×5 ColorMatrix), `35` total filter passes (`7/frame`).
  - **Audio:** `14,700 B` stereo 16-bit PCM across 5 frames (`2,940 B/frame` exact for 44,100 Hz / 60 FPS; `1,278` non-zero PCM samples from embedded 4-bit IMA-ADPCM chime).
  - **Stage3D AGAL 3D Cube:** `5/5` frames emitted valid `CF3D` v1 streams via `CMD_STAGE3D_STREAM` (`stage3dDrawCalls = 5`, 12 triangles rotating via AS3 `Matrix3D`).
  - **Live AS3 Traces:**
    - `E4X: engine=CleverFlash shader=m44 audio=ADPCM`
    - `RegExp: test=true replace=CF#030 -> AGAL#2026`
    - `Stage3D: CleverFlash Stage3D AGAL (HLSL5+GLSL3)`

### 6.2 Production Real-World SWF Verification & ABC → WASM JIT Scan (Desktop D3D11 v0.3.0)

**Final Verified v0.3.0 Artifacts:**
- `dist/clever_flash.exe`: **`2,805.5 KB`** (`2,872,832 B`, `-Wall -Wextra -Werror`, `0` external DLLs; Windows built-in `d3d11`, `dxgi`, `winmm`, `windowscodecs`, dynamic `d3dcompiler_47.dll`)
- `dist/clever_flash.wasm`: **`1,673.1 KB`** (`1,713,268 B`, `0` external imports — WASM import section absent)
- Source purity check across `src/**/*.clvr`: **`0` `unsafe`**, **`0` `extern`**, **`caps = []`**

| SWF Target | Load / Meta | D3D11 4× MSAA Steady CPU / GPU & RAM | Real GPU Filters / Draws | `cfJitScanSwf` Compiled / Total |
| :--- | :--- | :--- | :--- | :---: |
| **`Demo #4` (Phase 4–5)** | `0.21 ms` · `28.1 KB` | `1.89 ms` CPU / `0.31 ms` GPU · **`27.05 MB` WS** | `7` filter passes · `1` Stage3D cube · `2940 B/f` PCM | **`5 / 5`** (`14` total, `305 B`, `0.20 ms`) |
| **`child-loader.swf`** (CWS v25) | `0.61 ms` · `567 B` | `0.02 ms` CPU / `0.31 ms` GPU · **`27.29 MB` WS** | `5` draws · `115` curves · all 3 `[child-loader]` traces | **`21 / 21`** (`494` total, `2,675 B`, `1.74 ms`) |
| **`zws-loader.swf`** (ZWS v51 LZMA) | `7.28 ms` · `297 B` | `0.01 ms` CPU / `0.27 ms` GPU · **`22.83 MB` WS** | ZWS LZMA1 + ABC 47.16 (`306` AVM2 ops) | — |
| **`large-avm2-app.swf`** (2.17 MB) | `9.56 ms` · `76.4 KB` | `0.95 ms` CPU / `3.63 ms` GPU · **`40.76 MB` WS** | **`9` real `PlaceObject3` filter passes** · `10,180` curves · `16,776` ops | **`590 / 590`** (`6,745` total, `40,415 B`, `11.88 ms`) |
| **`asset-bundle-a.swf`** (Wheel of Doom) | `0.60 ms` · `4.9 KB` | `0.65 ms` CPU / `3.17 ms` GPU · **`28.77 MB` WS** | **`28` real `PlaceObject3` filter passes** · `5,375` curves · `269` nodes | **`10 / 10`** (`103` total, `611 B`, `0.20 ms`) |

### 6.3 Live Chromium WebGL2 + V8 `WebAssembly.instantiate()` ABC → WASM JIT Verification

Verified live in Chromium (`http://127.0.0.1:8791/web/`) across all 5 demos (`#0`–`#4`) with **0 console errors** and **0 failed requests**:
- **Demo `#4` Live WebGL2:** `116 FPS`, `Filters: 7`, `Stage3D Draws: 1`, `Audio Ch: 1`, `WASM Heap 15.50 MB`, `LRU 19.8 KB`, live rotating Stage3D AGAL→GLSL ES 3.00 3D cube + Blur/Glow/DropShadow/ColorMatrix + all 3 AS3 traces (`E4X`, `RegExp`, `Stage3D`).
- **Live V8 JIT (`LIVE V8: 3/3 BIT-EXACT`):**

| Demo ID | Method Signature | ABC Ops / Blocks | Emitted `.wasm` | Live V8 `exports.run` === Interp Ref | Live V8 50,000-Call Microbenchmark |
| :---: | :--- | :---: | :---: | :---: | :--- |
| `0` | `fibLoop(30)` | `24` ops / `4` blocks | `419 B` | **`832040 === 832040`** (`PASS`) | **`13.80 ms` (`276 ns/call`)** |
| `1` | `fibBitwiseStress(50)` | `38` ops / `4` blocks | `535 B` | **`-327985956 === -327985956`** (`PASS`) | **`74.40 ms` (`1488 ns/call`)** |
| `2` | `switchBitwiseEval(2, 17, 5)` | `60` ops / `11` blocks | `862 B` | **`9 === 9`** (`PASS`) | **`1.30 ms` (`26 ns/call`)** |

All compiled real-SWF and synthetic `.wasm` modules passed structural validation (`wasmValidateBinary`) and live V8 `WebAssembly.validate()` + `new WebAssembly.Instance()` with `0` failures.

---

## 7. Remaining Phase 6 Roadmap

The following items remain intentionally scoped for Phase 6:
1. **Audio Bitstream Codecs & Stream Sync:** Full pure-CleverLang MP3 (Huffman + IMDCT + polyphase synthesis), Nellymoser, Speex, and AAC decoders; frame-synchronized `SoundStreamBlock` timeline playback.
2. **Video Bitstream Codecs & FLV:** Sorenson Spark (H.263), On2 VP6 / VP6A, H.264/AVC, plus FLV container demuxing and `NetStream` playback.
3. **Live Host Networking, Remoting & Storage:** Host HTTP/HTTPS & TCP socket bridges for `URLLoader`, `URLStream`, `Loader.load()`, `Socket`, `XMLSocket`, `ExternalInterface`, AMF0/AMF3 `NetConnection` remoting, and persistent disk/IndexedDB `SharedObject` LSO storage.
4. **Layout, Typography & AIR/Flex Edge Cases:** `DefineScalingGrid` (9-slice scaling), `cacheAsBitmap`, `DefineFont4` + `flash.text.engine` (FTE/TLF), remaining `flash.display3D` enums/cubemap mip uploads, CrossBridge/FlasCC Alchemy stress verification, and an optional native x64/arm64 JIT backend.
