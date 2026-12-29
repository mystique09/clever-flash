# CleverFlash — Health Bars, Audio Stutter, 12 FPS / WASM Heap Collapse, Adobe Spec Audit & Multithreading Notes (2026-12-29)

## 1. Root Causes Found & Fixed

### A. Frozen Health Bars & Chaos Faction 2 Soft-Lock
1. **Reused `spriteIdx` arena slots left zombie `Avm1ClipMirror`s (`src/runtime/display.clvr`, `src/runtime/player.clvr`, `src/runtime/vm_bridge.clvr`, `src/avm1/builtins.clvr`, `src/avm1/vm.clvr`)**:
   - `allocSpriteInstance`/`allocEmptySpriteInstance` immediately reused freed `spriteIdx` indices without a generation `uid`. In `age-of-war.swf`, when `ennemy2.units.anims` transitioned `"walk" -> "attack"`, freed slot `sp=41` was reused before `avm1PruneDeadClips` ran, leaving a zombie clip with stale `_parent` so `_parent._parent._parent.hit()` resolved to `undefined` and froze base health at 100%. The same reuse bug also ate `musiccontrol`'s `onClipEvent(load)` on Chaos Faction 2's Main Menu.
   - **Fix:** Added strictly monotonic `SpriteInstance.uid` (preserved on dead slots, persisted in `CFST`) and `Avm1ClipMirror.spriteUid`, replaced all `avm1FindClipBySpriteIdx` calls with `avm1FindClipBySpriteUid`, and pruned mismatched `uid`s in `avm1PruneDeadClips`.
2. **Nested AVM1 closure `relStart` corruption (`src/avm1/vm.clvr`)**:
   - `DefineFunction2 (0x8E)` and `DefineFunction (0x9B)` subtracted `codeStart` even when executing inside an already-cached `codeBlob` (`existingBlobId != NO_HANDLE`), corrupting nested closures across Chaos Faction 2 (54 nested functions, including `players.out()`'s `bmclip.onEnterFrame` transition and `Sprite#1349` HUD health bars).
   - **Fix:** Check `val wasCached = existingBlobId != NO_HANDLE` before `avm1EnsureBlobId` and use `bodyStartAbs` directly when cached.
3. **Parent `DoAction` vs. child `onClipEvent(load)` ordering (`src/runtime/vm_bridge.clvr`)**:
   - `avm1SettleSpritesAndCmds` ran child `onClipEvent(load)` before parent `DoAction`, causing `p1`'s `_parent.enlarge(this)` on CF2 Frame 839 (`players`) to fail before `players` defined `enlarge()` and then get hidden by `p1..p5._visible = false`.
   - **Fix:** Integrated per-node `CONSTRUCT`/`LOAD` dispatch top-down inside `avm1RunPendingSpriteScriptsRec` (parent `DoAction` -> child `CONSTRUCT`/`LOAD` -> child `DoAction`).
4. **Hitbox bounds refresh, `_width`/`_height` <-> `_xscale`/`_yscale` coupling & `scriptLocked` (`src/runtime/display.clvr`, `src/runtime/vm_bridge.clvr`, `src/avm1/builtins.clvr`)**:
   - Added unscaled `(baseW, baseH)` on `Avm1ClipMirror`, `avm1RefreshClipBounds` after script `gotoAndStop`/`gotoAndPlay`/`nextFrame`/`prevFrame`/`gotoLabel`, bidirectional `_width`/`_height` <-> `_xscale`/`_yscale` coupling, `DisplayNode.scriptLocked`, unlocked timeline->VM transform sync, and RGB `cxform` preservation during `avm1SyncDirtyTransformsToDisplayList`.
5. **CF2 Survival `SIGILL` (`ud2`) trap (`src/avm1/builtins.clvr`)**:
   - Guarded `.truncI32()` float overflow traps on `NaN`/`Inf` in `NAT_SOUND` (`start`/`setVolume`/`setPan`), `natScheduleTimer`, `avm1ClipToCxform`, `avm1NumberToRadixStr`, `natCallDate`, `NAT_COLOR.setTransform`, and `NAT_SHAREDOBJ` via `avm1ClampF64ToI32`.

### B. 12 FPS Collapse & 91–307 MB WASM Heap Explosion
- **Root cause (native PC sampling + V8 WASM profiling):** `avm1CollectGarbage` had **0 runtime callers**. Every AVM1 function call leaked `localObj` + `arguments` (+25–38 objects/frame -> **62,826 objects** by Frame 2,499, **81.6%** dead tombstones in `vm.clips`, **20.4×** duplicated `codeBlobs`), bloating `CFST` from `56 KB -> 4.16 MB` and amplifying to `91–307 MB` under WASM's non-coalescing power-of-2 free lists. ~60% of CPU went to serializing leaked objects, ~20% to tombstone scans, and only 3.36% to AVM1 bytecode!
- **Fixes:**
  - Wired automatic GC + `vmCompactTrailingDeadObjs` (`src/vm/heap.clvr`, `src/runtime/vm_bridge.clvr`) keeping `heap.graphics` and static native closures intact.
  - Deduplicated `vm.codeBlobs` & `vm.closurePools`, reused `vm.clips` tombstones (`src/avm1/vm.clvr`).
  - Added interstitial rAF fast-skip in `stepAvm1PreRender` when `vmFrameTicks == 0` and no input/gfx/TF events occurred.
  - Optimized `web/webgl2_renderer.mjs`: `preserveDrawingBuffer: false`, GL state cache (`curProg`, `curVao`, `curBlend`, `curStencil`, `curColorMask`), skipped gradient uniform uploads on solid fills, reused `Float32Array` scratch buffers.

### C. MP3 & WebAudio / Desktop `winmm` Audio Stuttering
1. **MP3 bit-reservoir pre-roll (`src/media/mp3.clvr`, `src/media/audio.clvr`)**:
   - `mp3DecodeSlice` previously pre-rolled only 1 frame, causing **59.8% silence dropouts** on CF2 80 kbps MP3 (`mdb > 225` on 70%+ of frames) and **5.52× boundary clicks** on Age of War 160 kbps MP3; `SoundStreamBlock` reset `mp3DecoderNew()` every block (**97.37% silence**).
   - **Fix:** Dynamic 3–7 frame pre-roll (`8`-slot scan ring + `16`-slot decode hint ring) and `decodeMp3StreamBlockWithPreroll` — verified **bit-exact (`mismatch=0, maxDiff=0`)** against persistent full-stream decode across both SWFs!
2. **Fractional sample accumulator (`src/runtime/player.clvr`)**: Replaced `[256..2048]` hard clamp with exact `44.1 * dtMs + frac` accumulator capped at `8820` samples (`200 ms`).
3. **`NAT_SOUND` (`src/avm1/builtins.clvr`)**: Initialized `duration = undefined` (fixes CF2 music-start checks) and guarded `NaN` volume/pan.
4. **Browser `AudioWorklet` & Desktop `winmm` (`web/app.mjs`, `host/src/cf_d3d11.c`, `host/src/cf_main.c`)**:
   - Added Blob-URL `AudioWorkletProcessor` (`16384`-frame ring buffer, `~66.7 ms` prefill, resampling, soft underrun fade, graceful `BufferSource` fallback) + `200 ms` `dtMs` clamp.
   - Doubled Desktop `winmm` ring to `16` slots and added `cf_audio_reset()`.

### D. Adobe AS2 / AS3 Specification Audit & P0 Fixes Shipped
- **Wire-format parsers (`src/swf/*.clvr`, `src/avm2/abc.clvr`, AVM1 opcode framing/stack order):** Strongly spec-compliant.
- **P0/P1 semantic fixes landed in this wave:**
  - Case-sensitive `ActionEquals2` string `==` in SWF 5–8 (`src/vm/coerce.clvr`).
  - `CLIPACTIONS` Byte 1 mouse events (`Press`, `Release`, `ReleaseOutside`, `RollOver`, `RollOut`) + `Construct` (`src/avm1/vm.clvr`, `src/runtime/vm_bridge.clvr`).
  - AVM2 `newcatch (0x5A)` slot-1 variable mapping, ABC getter override precedence + non-recursive `getsuper`/`setsuper` on native supers, and 16-bit sign-extension on `pushshort (0x25)` (`src/avm2/vm.clvr`).
- **Remaining larger structural spec items tracked for next wave:**
  - AVM1 `-16384`/`+16384` depth bias + 32-bit depths, depth-tracked `SuperObject` for multi-level `super()`, `Object.registerClass` + frame-timed `DoInitAction`, AVM2 per-script global slot tables & namespace-aware trait resolution, per-instance `EditText` override keying.

## 2. Live Verification Results (`dist/clever_flash.wasm` 2436.0 KB, `dist/clever_flash.exe` 4015.5 KB)
- `clever check src/clever_flash.clvr`: `ok: 2208 functions, 84 laws` (`0 unsafe`, `0 extern`, `caps = []`)
- `clever test src/proofs/laws.clvr`: **`220/220 laws ok, 0 failed`**
- **Age of War (`age-of-war.swf`, live Chromium WebGL2):**
  - **FPS:** `12 FPS` -> **`120 FPS` sustained** (10× improvement, VSync-capped)
  - **WASM Heap:** `91–307 MB` -> **`23.31–23.63 MB` flat** across `6.4M+` VM ops
  - **Health bars:** Base health bar shrinks smoothly (`100% -> 55% -> 25% -> Defeat`); unit hover health bar renders above fighting units; `Audio Ch: 1`, `0` console errors.
- **Chaos Faction 2 (`chaos_faction_2.swf`, live Chromium WebGL2):**
  - **Main Menu (`Frame 813`):** `Audio Ch: 1` (was `0`)
  - **Deathmatch Character Select (`Frame 839`):** All 6 cards render distinct labels (`P1`–`P6`), right-side-up tooltips dismiss cleanly via `unloadMovie()`, Character Picker shows distinct names (`Zack`, `Dexter`, `Punk`, `Random`, ...) at **`62 FPS`** with **`Filters: 111`** (up from `12 FPS`) and **`Audio Ch: 1`** (up from `0`).
  - **Survival Active Gameplay (`Frame 903`):** Both fighters stand cleanly on the sidewalk/platforms (fixed `with (target)` built-in clip property lookup + `avm1ClipLocalBounds` `(baseMinX, baseMinY)` / double-scale bug), `ArrowRight`/`ArrowUp`/`ArrowLeft`/`Z`/`X` movement & jumping work smoothly at **`104–120 FPS`**, **`WASM Heap 74.06 MB`**, **`Audio Ch: 1`–`4`**, `0` console/WASM errors.

## 3. Follow-Up Wave Fixes (2026-12-29, `dist/clever_flash.wasm` 2442.2 KB, `dist/clever_flash.exe` 4024.5 KB)
1. **AVM1 `with (target)` built-in clip property resolution (`src/avm1/vm.clvr`):** Added `avm1WithObjHasProp` so `GetVariable`/`SetVariable`/`ResolveCallTarget` inside `with (target)` resolve `_x`, `_y`, `_xscale`, `_yscale`, `_rotation`, `_alpha`, `_visible`, `_width`, `_height`, `_currentframe`, `_parent`, `text`, and child clips on `target` instead of falling through to `_root`.
2. **True local origin & non-double-scaled `avm1ClipLocalBounds` (`src/avm1/builtins.clvr`, `src/runtime/vm_bridge.clvr`):** Persisted unscaled `(baseMinX, baseMinY, baseW, baseH)` on `Avm1ClipMirror` so `hitTest`/`getBounds` no longer shift centered platforms/fighters downward or square their scale.
3. **Per-instance `SwfEditTextOverride` + dynamic GPU slot `0xFC00` (`src/runtime/player.clvr`, `src/runtime/vm_bridge.clvr`):** Keyed overrides by `(parentSpriteUid, depth, charId)` with dead-sprite pruning so shared `DefineEditText` characters (`P1`–`P6`, 50 character picker names, tooltips, multi-player HUDs) render independently.
4. **Implemented `MovieClip.unloadMovie()` & global `unloadMovie()` (`src/avm1/builtins.clvr`, `src/runtime/vm_bridge.clvr`):** Clears unloaded sprite children & event listeners (`AVM1_CMD_UNLOAD_MOVIE`), fixing stuck/upside-down tooltips.
5. **Scoped `Sound.stop()` & loop-seam audio fix (`src/avm1/builtins.clvr`, `src/runtime/vm_bridge.clvr`, `src/runtime/player.clvr`):** `new Sound(mc).stop()` now stops only its own channel (`VM_AUD_STOP_CHAN`) instead of `VM_AUD_STOP_ALL`; fixed `wrapAt == 0` exact loop boundary wrap.
6. **Scissor-boxed dirty-rect WebGL2 filter FBOs & 25-key input (`web/webgl2_renderer.mjs`, `web/app.mjs`, `src/runtime/vm_bridge.clvr`):** Tracks per-group screen-space bbox + per-slot `dirtyRect` to scissor MSAA clears, resolves, blur/shadow/glow passes, and composites (`Filters: 111`: `12 FPS` → `62 FPS`); expanded `keysMask` from 14 to 25 keys (`C/V/T/P/Esc/Q/E/I/J/K/L`).

