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

## 2. Exact Next Steps When Resuming

1. **Fix 1 Remaining AVM2 Regression in `super-mario-bros-crossover-3.swf` (`MapPack` Scott Bilas `Enum.initEnum`):**
   - Diagnostic: `[CF:ERR:AVM2] Uncaught exception: Error: Constant type '[class Object]' does not match its enum class '[class MapPack]' (in com.smbc::SuperMarioBrosCrossover::method#2)`.
   - Mechanism: Scott Bilas's `Enum.initEnum(inType)` inspects `describeType(inType).constant` and compares `inType[constant.@name].constructor` (or `Object(constantInstance).constructor`) against `inType`.
   - Check why `constantInstance.constructor` formatted as `"[class Object]"` instead of `"[class MapPack]"` (specifically: check `OBJ_CLASS.toString()` in `src/avm2/builtins.clvr` around line `10050+` so `[class <Name>]` prints `vm.classes[cIdx].name` rather than `Object`, AND check whether `IC_PROP_SLOT` / `avm2GetProp` hits `Object.prototype.constructor` before `avm2GetNativeProp` on `MapPack` instances).
2. **Re-run Full 171-SWF Gauntlet (`scratch\run_gauntlet.ps1`):**
   - Confirm `171 / 171` SWFs pass with `0` crashes, `0` `[CF:ERR:*]`, and `0` unsupported video codec warnings.
3. **Update Audit Doc & Commit/Push:**
   - Update `docs/notes/flash-games-directory-171-audit-2026-12-30.md` with final v1.0.0 metrics, re-sync `F:\Dev\reforged\crates\web\assets\clever_flash.wasm`, create clean grouped git commits in `F:\Dev\clever-flash`, and `git push origin master`.
