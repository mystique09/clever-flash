# Flash Games Directory 171-SWF + Downloads Audit & Chaos Faction 2 Multi-Scene Verification (2026-12-30)

## Executive Summary

- **204 Valid SWFs Verified (`171` offline catalog SWFs + `33` valid `Downloads` SWFs; v1.0.0 final re-verification on `clever 0.5.0`):**
  - **`0` Native Crashes / `0` Load Failures**
  - **`0` `[CF:ERR:*]` Runtime Errors** (`171 / 171` catalog SWFs and `33 / 33` valid `Downloads` SWFs run with `ERR = 0`)
  - **`0` Unsupported Video or Audio Codec Warnings** (H.263 / On2 VP6 / ScreenVideo v2 / Nellymoser / Speex / HE-AAC implemented natively in `src/media/`)
  - **`142` Formal Bit-Vector Safety Laws + `220` Property Tests Verified** (`clever check`: `3,050` functions / `84` laws + `595` functions / `220` laws; `clever prove --verify` + `clever test --n 200`, `0` failed)
  - **Purity Preserved:** `0 unsafe`, `0 extern`, `caps = []`, `0` external DLLs (`dist/clever_flash.exe` `6,961.5 KB`), `0` external WASM imports (`dist/clever_flash.wasm` `4,067.9 KB`, synced to `F:\Dev\reforged\crates\web\assets\clever_flash.wasm`)

---

## 1. Chaos Faction 2 Interactive Multi-Scene Verification

Exercised `_______________________chaos_faction_2.swf` end-to-end across `1,100+` frames and `16` interactive UI transitions (`ERR = 0`, steady `87–156` GPU draw calls/frame):

1. **Title -> Main Menu -> Campaign -> Zone 1 -> Character Editor:**
   - Verified arrow cycling (`<` / `>`) across all character parts, presets, and colors with **zero** overlapping character sprites, **zero** spurious modals/popups, and **zero** `"undefined"` labels.
2. **Deathmatch Setup -> Add/Remove Player Slots -> Pause / Settings -> Live Arena Combat:**
   - Verified live player movement, jumping, attacks, crate pickups, dynamic health/stock HUD updates, and audio mixing without stutter.

### Key Root Causes Fixed for Chaos Faction 2 & Multi-Scene AVM1 Games

- **Exact SWF Timeline Sync & `RemoveObject2` Cleanup (`src/runtime/player.clvr`, `src/runtime/vm_bridge.clvr`):**
  - Prevents multi-frame character selector clips and modal overlays from stacking all character parts simultaneously when cycling arrows (`gotoAndStop`).
- **Button Hit-Test Bounds & Modal Visibility Guard (`src/runtime/display.clvr`, `src/runtime/player.clvr`):**
  - Hidden (`_visible == false`) or detached (`removed == true`) buttons and MovieClips no longer intercept mouse clicks or trigger phantom dialogs.
- **SWF v7+ `"undefined"` String Conversion vs SWF v6 `""` (`src/avm1/vm.clvr`, `src/swf/font_text.clvr`):**
  - Uninitialized dynamic text variables and `EditText` bindings follow exact Adobe SWF version coercion rules so HUD text fields never spam `"undefined"`.
- **External Portal / Bridge API Safety (`src/avm1/builtins.clvr`, `src/avm2/builtins.clvr`):**
  - Offline games invoking Mochi/Kongregate/ArmorGames/Newgrounds/ExternalInterface bridge stubs degrade cleanly without throwing uncaught null dereferences.

---

## 2. Wave 1–7 Engine & VM Fixes Across the 171-SWF Catalog

### A. Signed `I32` MovieClip Depths (`-16384` SWF Timeline Offset)
- **Root Cause:** Flash Player maps static SWF timeline depths `[0..65535]` to ActionScript depths `[-16384..49151]`, reserves `1048575` (`0xFFFFF`) for `mx.managers.DepthManager`, and places dynamic helper clips at negative depths (`-1`, `-2`, `-16383`). Storing `Avm1ClipMirror.depth` as unsigned `U16` wrapped `1048575` and negative depths into `[0..65535]`, causing `getNextHighestDepth()` and `DepthManager.buildDepthTable()` in Flash MX 2004 games (`interactive-buddy.swf`) to spin until `Step budget exhausted`.
- **Fix (`src/avm1/builtins.clvr`, `src/avm1/vm.clvr`, `src/runtime/vm_bridge.clvr`):**
  - Upgraded `Avm1ClipMirror.depth` and delta serialization (`binPushI32` / `curReadI32`) to signed `I32`.
  - `_root` sits at `-16384`, timeline placements convert via `swfDepth.toI32() - 16384`, dynamic `DisplayNode` attachment converts back via `avm1ScriptDepthToDisplay`, and `getNextHighestDepth()` scans signed `I32` depths below `1048575`.
  - Result on `interactive-buddy.swf`: eliminated `Step budget exhausted` and reduced Frame-25 initialization from `6.49M` ops to `1.31M` ops (`14.4 ms` avg frame time).

### B. AS2 `XML` / `XMLNode` Canonical 1-to-1 Wrappers & MX v2 Component Support
- **Root Cause:** Flash MX 2004 `MenuBar` / `Menu` / `MenuDataProvider` mutates XML nodes (`addMenu`, `addMenuItem`, `attributes.instanceName = ...`) and looks them up across `childNodes`, `firstChild`, and `parentNode`. Synthesizing fresh wrapper objects per property access lost custom properties and attribute mutations.
- **Fix (`src/vm/xml.clvr`, `src/avm1/builtins.clvr`, `src/avm1/vm.clvr`, `src/runtime/vm_bridge.clvr`):**
  - Added canonical `__cf_xml_nodes` 1-to-1 `ObjectId` caching per `XmlTree`, anonymous document root container semantics, live `.attributes` write-back to `XmlNode`, `XMLNode.insertBefore`, writable `nodeName`/`nodeValue`, and `childrenCreated` re-entrancy guards.
  - Result: `interactive-buddy.swf` renders the complete `File | Skins | Items | Modes | Settings | Help` MX `MenuBar` and interactive character stage with `ERR = 0`.

### C. Windows CleverLang C Foreign Stack Budget & AVM1 Recursion Depth
- **Root Cause:** Clever's generated C runtime (`CLV_STACK_FOREIGN`) only auto-detects OS pthread stack bounds on macOS/Linux and defaulted to `256 KB` (`128 KB` usable before `__builtin_trap()`) on `_WIN32`. Deep Flash MX 2004 v2 component trees (`MenuBar` -> `PopUpManager` -> `DepthManager` -> `UIObject.createClassObject` -> `attachMovie` -> `Menu.createChildren`) legitimately reach `35–48` nested ActionScript calls.
- **Fix (`src/avm1/vm.clvr`, `build.ps1`):**
  - Raised `AVM1_DEFAULT_DEPTH` from `64` to `128`.
  - Configured `build.ps1` with `-DCLV_STACK_FOREIGN=8388608u` (`8 MB`) and `-Xlinker /STACK:16777216` (`16 MB` Windows PE stack reserve).

### D. Structured `[CF:ERR:*]` / `[CF:WARN:*]` / `[CF:TRACE:*]` Diagnostics & AVM1/AVM2 Parity Fixes
- Added Ruffle-style `[CF:ERR:SWF|AVM1|AVM2]`, `[CF:WARN:*]`, and `[CF:TRACE:*]` ring buffer diagnostics surfaced in both Desktop (`--headless-diag` / console) and Web UI.
- Fixed AVM1 frame navigation queued actions (`GotoFrame`, `GotoLabel`, `GotoFrame2`), `DefineButton2` `OverUp -> OverDown` click dispatch, `CloneSprite` / `RemoveSprite`, `LoadVars` / `SharedObject`, AVM2 namespace-qualified multiname resolution, `ApplicationDomain.getDefinition`, `SoundChannel`, `BitmapData`, and `Timer` / `EventDispatcher` lifecycle edge cases across all 171 catalog SWFs.

### E. v1.0.0 E4X Attribute-Multiname Inline Cache Fix (`super-mario-bros-crossover-3.swf`)
- **Root Cause:** The AVM2 bytecode decoder in `src/avm2/vm.clvr` only skipped inline-cache slot allocation for runtime multinames (`avm2MnKindIsRuntime`), so static E4X attribute multinames (`ABC_CONST_QNAME_A` / `ABC_CONST_MULTINAME_A`, such as `constant.@name` in Scott Bilas's `Enum.initEnum`) were assigned an `icSlot` and routed through `avm2IcGetPropMiss` / `avm2IcSetPropMiss`, where `Avm2ResolvedMn(..., isAttr)` hardcoded `false`. That turned `constant.@name` into a child-element lookup returning `""`, causing `inType[""]` to coerce to `null`, `Object(null).constructor` to evaluate to `[class Object]`, and `MapPack` static initialization to throw `Error: Constant type '[class Object]' does not match its enum class '[class MapPack]'`.
- **Fix (`src/avm2/vm.clvr`):** Added `avm2MnKindIsAttr(k)`, excluded attribute multinames from IC slot allocation in the decoder, and propagated `isAttr` defensively in `avm2IcGetPropMiss` and `avm2IcSetPropMiss`.
- **Result on `super-mario-bros-crossover-3.swf`:** Completed all `90` gauntlet steps executing **`49,079,366` AVM2 ops** (`1.54 s` Frame-1 init, `0` timeouts) with **`0` errors and `0` warnings**.

---

## 3. Gauntlet Summary & Diagnostic Classification

### Catalog (`171` SWFs — v1.0.0 Final Re-Run) + `Downloads` (`33` Valid SWFs; `4` HTML/404 Stubs Excluded)

| Metric | 171-SWF Catalog (v1.0.0) | Downloads (33 Valid SWFs) |
| :--- | ---: | ---: |
| **Total Valid SWFs** | `171` (`97` AVM1, `74` AVM2) | `33` (`7` AVM1, `26` AVM2; `12` are AQW asset-only symbol libraries with `0` timeline draws by design) |
| **Crashes / Load Fails** | **`0`** | **`0`** |
| **`[CF:ERR:*]` Runtime Errors** | **`0`** | **`0`** |
| **Unsupported Video/Audio Codec Warnings** | **`0`** | **`0`** |
| **Zero-Error & Zero-Warning SWFs** | **`118`** (`116` strict drawing + non-timeout) | `28` |
| **SWFs Emitting Non-Fatal `[CF:WARN:*]`** | **`53`** (down from `56`) | `5` |

### Online / Server-Dependent SWFs (Skipped by Scope)
- `bloons-tower-defence-5.swf` is the online Ninja Kiwi `SASMMO` portal wrapper (`"Loading Ninja Kiwi profile... [Connect]"` attempting to load `https://assets.nkstatic.com/nklogin/Banana.swf` and live remote feeds). Offline standalone titles (`bloons-tower-defence.swf`, `bloons-tower-defence-2.swf`, `bloons-tower-defence-3.swf`, `bloons-tower-defence-4.swf`, `bloons-super-monkey.swf`) all load and render offline with `ERR = 0`.

### Understanding `[CF:WARN:*]` Diagnostics vs Remaining Roadmap
- **Non-Fatal Game/SDK Warnings (`[CF:WARN:AVM1]` / `[CF:WARN:AVM2]`):**
  - Like Ruffle's `--log-level warn`, CleverFlash logs every time ActionScript calls a method on `undefined`/`null` (which Adobe Flash Player silently evaluates to `undefined` in AS2). Almost all warnings in the 53 catalog SWFs come from:
    1. Offline MochiAds / CPMStar / Kongregate / Newgrounds telemetry calls (`connect`, `getAdURL`, `CustomMetric`, `connectMovie`).
    2. Original game author typos on uninitialized frame-1 variables (`gotoAndStop` / `removeMovieClip` on `undefined` before a clip spawns, or `Tyleundefined` / `undefinedsmallsuit` in Super Mario Flash).
- **Resolved in v1.0.0:**
  1. **Embedded Video & Audio Codecs (`0` warnings):** Pure-CleverLang On2 VP6 (`src/media/vp6.clvr`) and Sorenson Spark H.263 (`src/media/h263.clvr`) eliminated all `[CF:WARN:SWF] Unsupported video codec` warnings on `shift-2.swf` (`0` warnings total), `shift-4.swf`, and `electricman-2.swf`.
  2. **AVM2 Inline-Cache & Slab Interpreter Speedup:** Pre-decoded flat instruction slabs + monomorphic ICs cut `super-mario-bros-crossover-3.swf` Frame-1 `49.08M`-op init to `1.54 s` (`0` errs, `0` warns, `0` timeouts across `90` steps); `mad-arrow.swf` (self-unpacking archive) reaches `73` steps (`28` draws, `ERR = 0`) within the 12 s soft budget and remains a candidate for expanding the ABC-to-native/WASM JIT tier.
