# CleverFlash v1.0.0 — ReForged Live Blocker Verification & Resume Checkpoint (2026-12-30)

## 1. Completed & Verified in This Session

### Build & Formal Proofs (`build.ps1`)
- **Type-check:** `ok: 2968 functions, 84 laws` (`src/clever_flash.clvr`) + `ok: 514 functions, 220 laws` (`src/proofs/laws.clvr`)
- **Formal Bit-Vector Proofs & Property Tests:** `142` BV safety laws proven (`clever prove --verify`) + `220` property laws tested (`0` failed)
- **Compiled Binaries:**
  - Native Desktop Direct3D 11: `F:\Dev\clever-flash\dist\clever_flash.exe` (`7,052 KB`, `0 unsafe`, `0 extern`, `0` external DLLs)
  - WebAssembly: `F:\Dev\clever-flash\dist\clever_flash.wasm` (`4,186.1 KB`, `0` external WASM imports)
  - Synced to ReForged: `F:\Dev\reforged\crates\web\assets\clever_flash.wasm` (`4,186.1 KB`)

### Both ReForged Live Blockers Verified Fixed (`verify_reforged.exe`)
1. **Blocker 1 — Child `MovieClip` (`mcLogin`) & Unnamed `SymbolClass` `addFrameScript(0, frame1)` `stop()` Propagation:**
   - **Files Modified:** `src/avm2/vm.clvr` (`avm2Construct`, `avm2ConstructClassIdxSlab`, `avm2BindUnnamedTimelineSymbol`) and `src/runtime/vm_bridge.clvr` (`avm2SyncTimelineChildrenRec`).
   - **Verified on `Game3089.swf` (`F:\Dev\reforged\storage\gamefiles\Game3089.swf`):**
     - Root boots document class `Game`, navigates `gotoAndPlay("Login")` (frame `11/52`), advances `11 -> 12 -> 13`, and stops on frame `13/52` (`[CF:INFO:TIMELINE] root Stop (frame 13)`).
     - `mcLogin` (`spider_fla.game_1_cnt_6`) executes `frame1()` (`initLogin(); stop();`) and stays stopped on frame 1 across all 60 steps (`draws=38`, `nodes=87`, `errs=0`, `9.44 ms/step`), never marching into frames 38–47 (Artix Launcher error screen).
   - **Verified on `AvatarofDeathv2.swf` (`F:\Dev\reforged\storage\gamefiles\items\capes\AvatarofDeathv2.swf`, `--preview-symbols`):**
     - Unnamed `SymbolClass` cape/avatar clips bind via `avm2BindUnnamedTimelineSymbol`, run frame-0 `stop()`, and hold steady across 60 steps (`draws=308`, `nodes=650`, `errs=0`, `0.37 ms/step`).
2. **Blocker 2 — `Loader3.swf` (`BootBlob`) Off-by-8 Offset in `web/app.mjs` & Native Base64 Pre-Population (Zero WASM OOM):**
   - **Files Modified:** `web/app.mjs` (`tryPredecodeEmbeddedRfasInSwfBody` `rectOff = hasSwfHdr ? 8 : 0`) and `src/avm2/builtins.clvr` (`avm2DecodeBase64ToBytes`, `avm2ApplyHostEnvInit`, `NCLS_BYTEARRAY` `BootBlob` raw SWF preload).
   - **Verified on `Loader3.swf` (`F:\Dev\reforged\storage\gamefiles\Loader3.swf`) with 133 KB `bootCoreBase64` `CFIO` Host Init:**
     - `BootBlob` is natively populated with raw SWF bytes in O(N) before `LoaderBootstrap` runs, hitting `BootCodec.isSwf(bytes) == true -> loadCorePlainBytes(bytes, "raw")` on step 0 (`childSwfs=1`, `errs=0`, `26.7 ms` total for 15 steps, `103 KB` state, zero AS3 string-concat OOM).

---

## 2. Final Verification & Completion Status (2026-12-31, `clever 0.5.0`)

1. **[DONE] Fixed Remaining AVM2 Regression in `super-mario-bros-crossover-3.swf` (`MapPack` / `Enum.initEnum`):**
   - **Root Cause:** Static E4X attribute multinames (`ABC_CONST_QNAME_A` / `ABC_CONST_MULTINAME_A`, e.g. `constant.@name` in `Enum.initEnum`) were allocated an inline-cache slot in `src/avm2/vm.clvr` and routed through `avm2IcGetPropMiss` / `avm2IcSetPropMiss`, where `isAttr` was hardcoded to `false`. That resolved `constant.@name` as a child element (`""`), turning `inType[""]` into `null`, `Object(null)` into a plain `Object`, and `.constructor` into `[class Object]`.
   - **Fix (`src/avm2/vm.clvr`):** Added `avm2MnKindIsAttr(k)`, excluded attribute multinames from IC slot allocation in the decoder, and propagated `isAttr` defensively in `avm2IcGetPropMiss` and `avm2IcSetPropMiss`.
   - **Verified:** `super-mario-bros-crossover-3.swf` executes `49,079,366` ops across `90` steps with `0` errors, `0` warnings, and `0` timeouts.
2. **[DONE] Rebuilt Under `clever 0.5.0` & Re-ran Formal Proofs, ReForged Checks, and Full 171-SWF Gauntlet:**
   - **Type-check & Proofs:** `ok: 3050 functions, 84 laws` + `ok: 595 functions, 220 laws`; `142/142` BV proofs verified (`clever prove --verify`) + `220/220` property laws passed (`0` failed).
   - **Binaries:** `dist/clever_flash.exe` (`6,961.5 KB`, `0 unsafe`, `0 extern`, `0` external DLLs) and `dist/clever_flash.wasm` (`4,067.9 KB`, `0` external WASM imports, synced to `F:\Dev\reforged\crates\web\assets\clever_flash.wasm`).
   - **ReForged (`verify_reforged.exe`):** `Game3089.swf` (`finalFrame=13/52, draws=38, nodes=87, errs=0, 8.70 ms/step`), `Loader3.swf` + `133 KB` `BootBlob` (`childSwfs=1, errs=0, 29.9 ms` total), `AvatarofDeathv2.swf` (`draws=308, nodes=650, errs=0, 0.31 ms/step`).
   - **171-SWF Gauntlet:** `171 / 171` passed with `0` crashes, `0` load fails, `0` `[CF:ERR:*]`, `0` unsupported video/audio codec warnings, and `118` zero-error/zero-warning SWFs (`53` with non-fatal game/SDK warnings).
3. **[DONE] Updated Audit Doc, Synced WASM, Committed & Pushed to `origin/master`.**
