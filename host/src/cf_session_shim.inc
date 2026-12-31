/*
 * CleverFlash Persistent Session Export Shim (`host/src/cf_session_shim.inc`)
 *
 * Appended at compile time to `build/clever_flash_wasm.c` and `build/clever_flash.c`.
 * Holds up to 16 live `Buf<CfLiveSession>` pointers resident in linear memory across frames
 * so `cfSessionStep` runs with ZERO per-frame state serialization, ZERO ABC re-parsing,
 * and ZERO child-SWF re-decoding.
 *
 * Exported ABI (identical on WASM32 and Native Desktop):
 *   uint32_t  cfSessionCreate(const uint8_t *rawSwf, uint64_t rawSwf_len); // returns 1..16, or 0 on error
 *   uint8_t * cfSessionLastError(void);                                    // Bytes (caller calls clv_drop)
 *   uint8_t * cfSessionStep(uint32_t sessionId,
 *                           uint32_t dtMsBits, uint32_t mouseXBits, uint32_t mouseYBits,
 *                           CF_U8_ARG mouseButtons, CF_U8_ARG ctrlFlags,
 *                           uint32_t keysMask, CF_U16_ARG lastKeyCode, CF_U16_ARG lastCharCode,
 *                           const uint8_t *ioInBytes, uint64_t ioInBytes_len,
 *                           CF_U8_ARG previewFlags);                       // CFFR v3 Bytes (nextStateLen = 0)
 *   uint8_t * cfSessionInspectSymbols(uint32_t sessionId);                 // Bytes `charId:Name\n`
 *   uint8_t * cfSessionGetBody(uint32_t sessionId);                        // Bytes (decompressed SWF body)
 *   uint8_t * cfSessionGetMeta(uint32_t sessionId);                        // Bytes (`CFSW` metadata)
 *   void      cfSessionDestroy(uint32_t sessionId);
 */

#ifdef __wasm__
#define CF_SHIM_EXPORT(name) __attribute__((export_name(#name)))
#define CF_U8_ARG  uint32_t
#define CF_U16_ARG uint32_t
#else
#define CF_SHIM_EXPORT(name)
#define CF_U8_ARG  uint8_t
#define CF_U16_ARG uint16_t
#endif

#define CF_MAX_SESSIONS 16u

static uint64_t g_cf_session_slots[CF_MAX_SESSIONS];
static uint8_t *g_cf_session_last_err = (uint8_t *)0;

static void cf_shim_set_err(uint8_t *err_bytes) {
  if (g_cf_session_last_err != (uint8_t *)0) {
    CF_FN_DROP(g_cf_session_last_err);
    g_cf_session_last_err = (uint8_t *)0;
  }
  g_cf_session_last_err = err_bytes;
}

CF_SHIM_EXPORT(cfSessionCreate)
uint32_t cfSessionCreate(const uint8_t *restrict rawSwf, uint64_t rawSwf_len) {
  uint32_t slot_idx = CF_MAX_SESSIONS;
  for (uint32_t i = 0u; i < CF_MAX_SESSIONS; i++) {
    if (g_cf_session_slots[i] == UINT64_C(0)) {
      slot_idx = i;
      break;
    }
  }
  if (slot_idx >= CF_MAX_SESSIONS) {
    return 0u;
  }
  uint8_t *hd = CF_FN_ALLOC(rawSwf, rawSwf_len);
  uint64_t slot_val = (uint64_t)(__UINTPTR_TYPE__)hd;
  uint8_t *valid_b = CF_FN_OP((uint8_t *)&slot_val, 0u);
  uint64_t valid_len = CF_FN_BYTES_LEN(valid_b);
  CF_FN_DROP(valid_b);
  if (valid_len == UINT64_C(0)) {
    uint8_t *err = CF_FN_OP((uint8_t *)&slot_val, 1u);
    cf_shim_set_err(err);
    uint8_t *cl = CF_FN_OP((uint8_t *)&slot_val, 4u);
    CF_FN_DROP(cl);
    CF_FN_DROP((uint8_t *)(__UINTPTR_TYPE__)slot_val);
    return 0u;
  }
  cf_shim_set_err((uint8_t *)0);
  g_cf_session_slots[slot_idx] = slot_val;
  return slot_idx + 1u;
}

CF_SHIM_EXPORT(cfSessionLastError)
uint8_t *cfSessionLastError(void) {
  if (g_cf_session_last_err == (uint8_t *)0) {
    return CF_FN_BYTES_NEW(UINT64_C(0));
  }
  uint64_t n = CF_FN_BYTES_LEN(g_cf_session_last_err);
  uint8_t *copy = CF_FN_BYTES_NEW(n);
  if (n > UINT64_C(0)) {
    const uint8_t *src = CF_FN_BYTES_DATA(g_cf_session_last_err);
    uint8_t *dst = CF_FN_BYTES_DATA(copy);
    __builtin_memcpy(dst, src, (size_t)n);
  }
  return copy;
}

CF_SHIM_EXPORT(cfSessionStep)
uint8_t *cfSessionStep(
  uint32_t sessionId,
  uint32_t dtMsBits,
  uint32_t mouseXBits,
  uint32_t mouseYBits,
  CF_U8_ARG mouseButtons,
  CF_U8_ARG ctrlFlags,
  uint32_t keysMask,
  CF_U16_ARG lastKeyCode,
  CF_U16_ARG lastCharCode,
  const uint8_t *restrict ioInBytes,
  uint64_t ioInBytes_len,
  CF_U8_ARG previewFlags
) {
  if (sessionId == 0u || sessionId > CF_MAX_SESSIONS || g_cf_session_slots[sessionId - 1u] == UINT64_C(0)) {
    return CF_FN_BYTES_NEW(UINT64_C(0));
  }
  return CF_FN_STEP(
    (uint8_t *)&g_cf_session_slots[sessionId - 1u],
    dtMsBits, mouseXBits, mouseYBits,
    mouseButtons, ctrlFlags, keysMask, lastKeyCode, lastCharCode,
    ioInBytes, ioInBytes_len, previewFlags
  );
}

CF_SHIM_EXPORT(cfSessionInspectSymbols)
uint8_t *cfSessionInspectSymbols(uint32_t sessionId) {
  if (sessionId == 0u || sessionId > CF_MAX_SESSIONS || g_cf_session_slots[sessionId - 1u] == UINT64_C(0)) {
    return CF_FN_BYTES_NEW(UINT64_C(0));
  }
  return CF_FN_OP((uint8_t *)&g_cf_session_slots[sessionId - 1u], 2u);
}

CF_SHIM_EXPORT(cfSessionGetBody)
uint8_t *cfSessionGetBody(uint32_t sessionId) {
  if (sessionId == 0u || sessionId > CF_MAX_SESSIONS || g_cf_session_slots[sessionId - 1u] == UINT64_C(0)) {
    return CF_FN_BYTES_NEW(UINT64_C(0));
  }
  return CF_FN_OP((uint8_t *)&g_cf_session_slots[sessionId - 1u], 3u);
}

CF_SHIM_EXPORT(cfSessionGetMeta)
uint8_t *cfSessionGetMeta(uint32_t sessionId) {
  if (sessionId == 0u || sessionId > CF_MAX_SESSIONS || g_cf_session_slots[sessionId - 1u] == UINT64_C(0)) {
    return CF_FN_BYTES_NEW(UINT64_C(0));
  }
  return CF_FN_OP((uint8_t *)&g_cf_session_slots[sessionId - 1u], 5u);
}

CF_SHIM_EXPORT(cfSessionDestroy)
void cfSessionDestroy(uint32_t sessionId) {
  if (sessionId == 0u || sessionId > CF_MAX_SESSIONS || g_cf_session_slots[sessionId - 1u] == UINT64_C(0)) {
    return;
  }
  uint8_t *cl = CF_FN_OP((uint8_t *)&g_cf_session_slots[sessionId - 1u], 4u);
  CF_FN_DROP(cl);
  CF_FN_DROP((uint8_t *)(__UINTPTR_TYPE__)g_cf_session_slots[sessionId - 1u]);
  g_cf_session_slots[sessionId - 1u] = UINT64_C(0);
}
