/*
 * CleverFlash v0.4.0 — Native Desktop Win32 + D3D11 Player, CFIO v1, Audio & JIT CLI
 * (host/src/cf_main.c)
 *
 * Usage:
 *   clever_flash.exe [file.swf | --swf file.swf]             Interactive player (default: Showcase 0)
 *   clever_flash.exe --demo <0..5>                           Run built-in SWF showcase (5=Phase 6 Full)
 *   clever_flash.exe [src] --preview-symbols [--fit-stage]   Auto-instantiate SymbolClass & center on stage
 *   clever_flash.exe [src] --list-symbols                    Print exported SymbolClass `charId:Name` list
 *   clever_flash.exe [src] --capture out.bmp [--frames 30] [--width 960] [--height 600]
 *                    [--play] [--click F,X,Y] [--key-at F,MASK]
 *                    [--no-diag] [--trace-verbose]
 *                    [--mouse X Y BTN] [--keys MASK] [--type TEXT]
 *                    [--base-dir DIR] [--offline]            Headless 4x MSAA GPU render + telemetry report
 *   clever_flash.exe [src] --jit-bench [--frames N]          ABC->WASM 1.0 JIT compiler & real-SWF scan report
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "cf_host.h"

#include <windows.h>
#include <windowsx.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Generated Pure-CleverLang C ABI ---- */
extern uint32_t cfVersion(void);
extern uint8_t *cfGenerateDemoSwf(uint32_t sceneId);
extern uint8_t *cfLoadSwf(const uint8_t *restrict rawSwf, uint64_t rawSwf_len);
extern uint8_t *cfStepFrameEx(
  const uint8_t *restrict metaBytes, uint64_t metaBytes_len,
  const uint8_t *restrict swfBody, uint64_t swfBody_len,
  const uint8_t *restrict stateBytes, uint64_t stateBytes_len,
  uint32_t dtMsBits, uint32_t mouseXBits, uint32_t mouseYBits,
  uint8_t mouseButtons, uint8_t ctrlFlags,
  uint32_t keysMask, uint16_t lastKeyCode, uint16_t lastCharCode,
  const uint8_t *restrict ioInBytes, uint64_t ioInBytes_len,
  uint8_t previewFlags);
extern uint8_t *cfInspectSwfSymbols(
  const uint8_t *restrict metaBytes, uint64_t metaBytes_len);
extern uint8_t *cfJitCompileDemo(uint32_t demoId);
extern uint8_t *cfJitScanSwf(
  const uint8_t *restrict metaBytes, uint64_t metaBytes_len,
  const uint8_t *restrict swfBody, uint64_t swfBody_len);
extern uint8_t *clv_bytes_data(uint8_t *p);
extern uint64_t clv_bytes_len(uint8_t *p);
extern void     clv_drop(uint8_t *p);

static uint32_t f32_to_bits(float v) {
  uint32_t u = 0;
  memcpy(&u, &v, sizeof(u));
  return u;
}

static uint32_t read_u32_le(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t read_u64_le(const uint8_t *p) {
  uint64_t lo = read_u32_le(p);
  uint64_t hi = read_u32_le(p + 4);
  return lo | (hi << 32);
}

/* ---- `previewFlags` Bitmask & Headless Input Scheduling ---- */

#define CF_FLAG_PREVIEW_SYMBOLS  0x01u
#define CF_FLAG_FIT_STAGE        0x02u
#define CF_FLAG_DIAG_WARN        0x04u
#define CF_FLAG_DIAG_VERBOSE     0x08u

#define CF_MAX_SCHED_CLICKS      16u
#define CF_MAX_SCHED_KEYS        16u
#define CF_SCHED_KEY_HOLD_FRAMES 4u

typedef struct {
  uint32_t frame;
  float    x;
  float    y;
} CfSchedClick;

typedef struct {
  uint32_t frame;
  uint32_t mask;
} CfSchedKey;

static bool parse_sched_click(const char *arg, CfSchedClick *out) {
  if (!arg || !out || arg[0] == '\0' || arg[0] == '-') return false;
  char *end1 = NULL;
  unsigned long f = strtoul(arg, &end1, 10);
  if (end1 == arg || *end1 != ',') return false;
  char *end2 = NULL;
  float x = strtof(end1 + 1, &end2);
  if (end2 == end1 + 1 || *end2 != ',') return false;
  char *end3 = NULL;
  float y = strtof(end2 + 1, &end3);
  if (end3 == end2 + 1 || *end3 != '\0') return false;
  out->frame = (uint32_t)f;
  out->x = x;
  out->y = y;
  return true;
}

static bool parse_sched_key(const char *arg, CfSchedKey *out) {
  if (!arg || !out || arg[0] == '\0' || arg[0] == '-') return false;
  char *end1 = NULL;
  unsigned long f = strtoul(arg, &end1, 10);
  if (end1 == arg || *end1 != ',') return false;
  const char *m_str = end1 + 1;
  if (m_str[0] == '\0' || m_str[0] == '-') return false;
  char *end2 = NULL;
  unsigned long m = strtoul(m_str, &end2, 0);
  if (end2 == m_str || *end2 != '\0') return false;
  out->frame = (uint32_t)f;
  out->mask = (uint32_t)m;
  return true;
}

static void headless_resolve_input(
    uint32_t frame_idx,
    float base_mx, float base_my, uint8_t base_mbtn, uint32_t base_keys,
    const CfSchedClick *clicks, uint32_t click_count,
    const CfSchedKey *keys, uint32_t key_count,
    float *out_mx, float *out_my, uint8_t *out_mbtn, uint32_t *out_keys) {
  float mx = base_mx;
  float my = base_my;
  uint8_t mbtn = base_mbtn;

  /* Step F-1: hover at (X, Y) with btn=0 */
  for (uint32_t i = 0u; i < click_count; i++) {
    if (clicks[i].frame > 0u && frame_idx == clicks[i].frame - 1u) {
      mx = clicks[i].x;
      my = clicks[i].y;
      mbtn = 0u;
    }
  }
  /* Step F+1: release at (X, Y) with btn=0 (takes precedence over a next click's hover) */
  for (uint32_t i = 0u; i < click_count; i++) {
    if (frame_idx == clicks[i].frame + 1u) {
      mx = clicks[i].x;
      my = clicks[i].y;
      mbtn = 0u;
    }
  }
  /* Step F: press at (X, Y) with btn=1 (highest precedence) */
  for (uint32_t i = 0u; i < click_count; i++) {
    if (frame_idx == clicks[i].frame) {
      mx = clicks[i].x;
      my = clicks[i].y;
      mbtn = 1u;
    }
  }

  uint32_t km = base_keys;
  for (uint32_t i = 0u; i < key_count; i++) {
    if (frame_idx >= keys[i].frame && (frame_idx - keys[i].frame) < CF_SCHED_KEY_HOLD_FRAMES) {
      km |= keys[i].mask;
    }
  }

  *out_mx = mx;
  *out_my = my;
  *out_mbtn = mbtn;
  *out_keys = km;
}

static void headless_step_timing(
    uint32_t frame_idx, bool play_mode, const CfTelemetry *prev_tel,
    float *out_dt_ms, uint8_t *out_ctrl) {
  if (play_mode) {
    *out_ctrl = 0u;
    if (frame_idx == 0u) {
      *out_dt_ms = 0.0f;
    } else {
      float frame_dur_ms = (prev_tel && prev_tel->frame_rate > 0.5f)
        ? (1000.0f / prev_tel->frame_rate)
        : 33.333f;
      *out_dt_ms = frame_dur_ms + 0.5f;
    }
  } else {
    *out_ctrl = (frame_idx == 0u) ? 0u : 0x02u;
    *out_dt_ms = 16.6667f;
  }
}

/* ---- Loaded SWF Session (Zero-Copy Pinned Body + Tiny Mutable State) ---- */

typedef struct {
  uint8_t *meta;
  size_t   meta_len;
  uint8_t *body;
  size_t   body_len;
  uint8_t *state;
  size_t   state_len;
  double   load_ms;
  size_t   raw_len;
  char     label[256];
} CfSession;

static void session_free(CfSession *s) {
  free(s->meta); s->meta = NULL; s->meta_len = 0;
  free(s->body); s->body = NULL; s->body_len = 0;
  free(s->state); s->state = NULL; s->state_len = 0;
}

static bool session_load_bytes(CfSession *s, const uint8_t *raw, size_t raw_len, const char *label) {
  session_free(s);
  cf_d3d11_clear_resources();
  cf_audio_reset();
  cf_io_reset_sockets();
  double t0 = cf_now_ms();
  uint8_t *res = cfLoadSwf(raw, (uint64_t)raw_len);
  double t1 = cf_now_ms();
  if (!res) { fprintf(stderr, "CleverFlash: cfLoadSwf returned NULL\n"); return false; }

  const uint8_t *p = clv_bytes_data(res);
  uint64_t n = clv_bytes_len(res);
  if (n < 8u) { clv_drop(res); return false; }

  uint32_t magic = read_u32_le(p);
  if (magic == 0x52524543u) { /* "CERR" */
    uint32_t elen = read_u32_le(p + 4);
    fprintf(stderr, "CleverFlash load error (%s): %.*s\n", label, (int)elen, (const char *)(p + 8));
    clv_drop(res);
    return false;
  }
  if (magic != 0x534C4643u || n < 16u) { /* "CFLS" */
    fprintf(stderr, "CleverFlash: unexpected CFLS magic 0x%08x\n", magic);
    clv_drop(res);
    return false;
  }

  uint32_t mlen = read_u32_le(p + 4);
  uint32_t blen = read_u32_le(p + 8);
  uint32_t slen = read_u32_le(p + 12);
  if (16u + (uint64_t)mlen + (uint64_t)blen + (uint64_t)slen > n) {
    fprintf(stderr, "CleverFlash: truncated CFLS bundle\n");
    clv_drop(res);
    return false;
  }

  s->meta = (uint8_t *)malloc(mlen ? mlen : 1u);
  s->body = (uint8_t *)malloc(blen ? blen : 1u);
  s->state = (uint8_t *)malloc(slen ? slen : 1u);
  if (mlen) memcpy(s->meta, p + 16u, mlen);
  if (blen) memcpy(s->body, p + 16u + mlen, blen);
  if (slen) memcpy(s->state, p + 16u + mlen + blen, slen);
  s->meta_len = mlen;
  s->body_len = blen;
  s->state_len = slen;
  s->load_ms = t1 - t0;
  s->raw_len = raw_len;
  snprintf(s->label, sizeof(s->label), "%s", label);

  clv_drop(res);
  return true;
}

static bool session_load_demo(CfSession *s, uint32_t scene_id) {
  uint8_t *swf = cfGenerateDemoSwf(scene_id);
  if (!swf) return false;
  char lbl[64];
  snprintf(lbl, sizeof(lbl), "Showcase #%u", scene_id);
  bool ok = session_load_bytes(s, clv_bytes_data(swf), (size_t)clv_bytes_len(swf), lbl);
  clv_drop(swf);
  return ok;
}

static void derive_parent_dir(const char *file_path, char *out, size_t out_cap) {
  if (!out || out_cap == 0u) return;
  out[0] = '\0';
  if (!file_path) return;
  const char *last_bs = strrchr(file_path, '\\');
  const char *last_fs = strrchr(file_path, '/');
  const char *sep = last_bs;
  if (last_fs && (!sep || last_fs > sep)) sep = last_fs;
  if (!sep) {
    snprintf(out, out_cap, ".");
    return;
  }
  size_t len = (size_t)(sep - file_path);
  if (len == 0u) len = 1u;
  if (len >= out_cap) len = out_cap - 1u;
  memcpy(out, file_path, len);
  out[len] = '\0';
}

static bool session_load_file(CfSession *s, const char *path, bool has_explicit_base_dir) {
  FILE *f = fopen(path, "rb");
  if (!f) { fprintf(stderr, "CleverFlash: cannot open '%s'\n", path); return false; }
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (sz <= 0) { fclose(f); fprintf(stderr, "CleverFlash: empty file '%s'\n", path); return false; }
  uint8_t *raw = (uint8_t *)malloc((size_t)sz);
  if (!raw) { fclose(f); return false; }
  size_t nr = fread(raw, 1, (size_t)sz, f);
  fclose(f);
  if (!has_explicit_base_dir) {
    char pdir[MAX_PATH];
    derive_parent_dir(path, pdir, sizeof(pdir));
    cf_io_set_base_dir(pdir);
  }
  bool ok = session_load_bytes(s, raw, nr, path);
  free(raw);
  return ok;
}

static void session_print_symbols(const CfSession *s) {
  if (!s || !s->meta || s->meta_len == 0u) return;
  uint8_t *res = cfInspectSwfSymbols(s->meta, (uint64_t)s->meta_len);
  if (!res) return;
  const uint8_t *p = clv_bytes_data(res);
  uint64_t n = clv_bytes_len(res);
  printf("=== Exported SymbolClass (%s) ===\n", s->label);
  if (n == 0u) {
    printf("  (none)\n");
  } else {
    fwrite(p, 1u, (size_t)n, stdout);
    if (p[n - 1u] != '\n') putchar('\n');
  }
  fflush(stdout);
  clv_drop(res);
}

static void print_trace_lines(const uint8_t *buf, uint32_t len) {
  if (!buf || len == 0u) return;
  uint32_t start = 0u;
  for (uint32_t i = 0u; i <= len; i++) {
    if (i == len || buf[i] == '\n') {
      uint32_t line_len = i - start;
      if (line_len > 0u && buf[start + line_len - 1u] == '\r') line_len--;
      if (line_len > 0u) {
        const char *line = (const char *)(buf + start);
        if (line_len >= 4u && memcmp(line, "[CF:", 4u) == 0) {
          printf("%.*s\n", (int)line_len, line);
        } else {
          printf("[trace] %.*s\n", (int)line_len, line);
        }
      }
      start = i + 1u;
    }
  }
  fflush(stdout);
}

static bool session_step(
    CfSession *s, float dt_ms, float mx, float my, uint8_t mbtns, uint8_t ctrl,
    uint32_t keys_mask, uint16_t last_key_code, uint16_t last_char_code,
    uint8_t preview_flags,
    bool exec_gpu, bool present, bool play_audio,
    CfTelemetry *tel_out, uint32_t *audio_len_out, uint32_t *io_out_len_out,
    double *cpu_step_ms, double *gpu_exec_ms) {
  static const uint8_t k_empty_io = 0u;
  size_t io_in_len = 0u;
  const uint8_t *io_in = cf_io_poll_responses(&io_in_len);

  double t0 = cf_now_ms();
  uint8_t *env = cfStepFrameEx(
    s->meta, (uint64_t)s->meta_len,
    s->body, (uint64_t)s->body_len,
    s->state, (uint64_t)s->state_len,
    f32_to_bits(dt_ms), f32_to_bits(mx), f32_to_bits(my),
    mbtns, ctrl, keys_mask, last_key_code, last_char_code,
    io_in ? io_in : &k_empty_io, (uint64_t)io_in_len,
    preview_flags);
  double t1 = cf_now_ms();
  if (!env) return false;

  const uint8_t *p = clv_bytes_data(env);
  uint64_t n = clv_bytes_len(env);
  if (n < 28u || read_u32_le(p) != 0x52464643u) { /* "CFFR" v3 (28-byte header) */
    clv_drop(env);
    return false;
  }

  uint32_t slen  = read_u32_le(p + 4);
  uint32_t clen  = read_u32_le(p + 8);
  uint32_t tlen  = read_u32_le(p + 12);
  uint32_t trlen = read_u32_le(p + 16);
  uint32_t alen  = read_u32_le(p + 20);
  uint32_t iolen = read_u32_le(p + 24);
  if (28u + (uint64_t)slen + (uint64_t)clen + (uint64_t)tlen +
      (uint64_t)trlen + (uint64_t)alen + (uint64_t)iolen > n) {
    clv_drop(env);
    return false;
  }

  /* Swap compact mutable state */
  uint8_t *next_st = (uint8_t *)malloc(slen ? slen : 1u);
  if (slen) memcpy(next_st, p + 28u, slen);
  free(s->state);
  s->state = next_st;
  s->state_len = slen;

  const uint8_t *cmd_ptr   = p + 28u + slen;
  const uint8_t *tel_ptr   = cmd_ptr + clen;
  const uint8_t *trace_ptr = tel_ptr + tlen;
  const uint8_t *audio_ptr = trace_ptr + trlen;
  const uint8_t *io_ptr    = audio_ptr + alen;

  if (tel_out) cf_decode_telemetry(tel_ptr, tlen, tel_out);
  if (audio_len_out) *audio_len_out = alen;
  if (io_out_len_out) *io_out_len_out = iolen;
  if (trlen > 0u) print_trace_lines(trace_ptr, trlen);
  if (iolen > 0u) cf_io_process_requests(io_ptr, iolen);
  if (play_audio && alen > 0u) cf_audio_submit_pcm(audio_ptr, alen);

  bool ok = true;
  double g0 = cf_now_ms();
  if (exec_gpu) {
    ok = cf_d3d11_execute_cmdbuf(cmd_ptr, clen, present);
  }
  double g1 = cf_now_ms();

  if (cpu_step_ms) *cpu_step_ms = t1 - t0;
  if (gpu_exec_ms) *gpu_exec_ms = exec_gpu ? (g1 - g0) : 0.0;

  clv_drop(env);
  return ok;
}

/* ---- ABC -> WebAssembly 1.0 JIT Benchmark & SWF Scanner ---- */

static bool run_jit_bench(const CfSession *sess_or_null) {
  uint32_t ver = cfVersion();
  printf("=== CleverFlash v%u.%u.%u ABC->WASM 1.0 JIT Benchmark ===\n",
         (ver >> 16) & 0xFFu, (ver >> 8) & 0xFFu, ver & 0xFFu);

  static const char *const arg_labels[3] = {
    "fibLoop(30)",
    "fibBitwiseStress(50)",
    "switchBitwiseEval(2, 17, 5)"
  };

  bool all_ok = true;
  for (uint32_t id = 0; id < 3u; id++) {
    double t0 = cf_now_ms();
    uint8_t *pkt = cfJitCompileDemo(id);
    double t1 = cf_now_ms();
    if (!pkt) {
      fprintf(stderr, "  [Demo %u] FAILED (NULL)\n", id);
      all_ok = false;
      continue;
    }
    const uint8_t *p = clv_bytes_data(pkt);
    uint64_t n = clv_bytes_len(pkt);
    if (n < 8u) {
      fprintf(stderr, "  [Demo %u] FAILED (short packet)\n", id);
      clv_drop(pkt);
      all_ok = false;
      continue;
    }
    uint32_t magic = read_u32_le(p);
    if (magic == 0x52524543u) { /* "CERR" */
      uint32_t elen = read_u32_le(p + 4);
      fprintf(stderr, "  [Demo %u] ERROR: %.*s\n", id, (int)elen, (const char *)(p + 8));
      clv_drop(pkt);
      all_ok = false;
      continue;
    }
    if (magic != 0x544A4643u || n < 32u) { /* "CFJT" */
      fprintf(stderr, "  [Demo %u] unexpected CFJT magic 0x%08x\n", id, magic);
      clv_drop(pkt);
      all_ok = false;
      continue;
    }

    uint32_t block_cnt = read_u32_le(p + 4);
    uint32_t op_cnt    = read_u32_le(p + 8);
    uint32_t param_cnt = read_u32_le(p + 12);
    uint64_t ref_bits  = read_u64_le(p + 16);
    uint32_t wasm_len  = read_u32_le(p + 24);
    uint32_t name_len  = read_u32_le(p + 28);
    double ref_val = 0.0;
    memcpy(&ref_val, &ref_bits, sizeof(ref_val));

    if (32u + (uint64_t)name_len + (uint64_t)wasm_len > n) {
      fprintf(stderr, "  [Demo %u] truncated CFJT payload\n", id);
      clv_drop(pkt);
      all_ok = false;
      continue;
    }
    const char *name_ptr = (const char *)(p + 32u);
    const uint8_t *wasm_ptr = p + 32u + name_len;
    bool wasm_hdr_ok = (wasm_len >= 8u &&
                        wasm_ptr[0] == 0x00u && wasm_ptr[1] == 0x61u &&
                        wasm_ptr[2] == 0x73u && wasm_ptr[3] == 0x6Du &&
                        read_u32_le(wasm_ptr + 4) == 1u);

    printf("  Demo #%u %-27s (%.*s): %4u B WASM (%s) | %2u blocks | %2u ops | %u params | ref = %.15g | %.2f ms\n",
           id, arg_labels[id], (int)name_len, name_ptr,
           wasm_len, wasm_hdr_ok ? "\\0asm v1" : "BAD HDR",
           block_cnt, op_cnt, param_cnt, ref_val, t1 - t0);
    if (!wasm_hdr_ok) all_ok = false;
    clv_drop(pkt);
  }

  if (sess_or_null && sess_or_null->meta && sess_or_null->body) {
    double s0 = cf_now_ms();
    uint8_t *spkt = cfJitScanSwf(
      sess_or_null->meta, (uint64_t)sess_or_null->meta_len,
      sess_or_null->body, (uint64_t)sess_or_null->body_len);
    double s1 = cf_now_ms();
    if (spkt) {
      const uint8_t *p = clv_bytes_data(spkt);
      uint64_t n = clv_bytes_len(spkt);
      if (n >= 24u && read_u32_le(p) == 0x534A4643u) { /* "CFJS" */
        uint32_t total_m    = read_u32_le(p + 4);
        uint32_t elig_m     = read_u32_le(p + 8);
        uint32_t comp_ok    = read_u32_le(p + 12);
        uint32_t total_wasm = read_u32_le(p + 16);
        uint32_t samp_len   = read_u32_le(p + 20);
        bool samp_ok = (samp_len == 0u) ||
                       (24u + (uint64_t)samp_len <= n && samp_len >= 8u &&
                        p[24] == 0x00u && p[25] == 0x61u && p[26] == 0x73u && p[27] == 0x6Du);
        printf("  SWF JIT Scan (%s): %u/%u eligible compiled (%u total ABC methods) | %u B WASM (sample %u B %s) | %.2f ms\n",
               sess_or_null->label, comp_ok, elig_m, total_m, total_wasm,
               samp_len, samp_ok ? "valid" : "invalid", s1 - s0);
        if (!samp_ok) all_ok = false;
      } else {
        fprintf(stderr, "  SWF JIT Scan: unexpected CFJS response\n");
        all_ok = false;
      }
      clv_drop(spkt);
    } else {
      fprintf(stderr, "  SWF JIT Scan: cfJitScanSwf returned NULL\n");
      all_ok = false;
    }
  }
  fflush(stdout);
  return all_ok;
}

/* ---- Interactive Win32 Window & TextField Input Queue ---- */

#define CF_KEY_Q_CAP 32u

typedef struct {
  uint16_t key_code;
  uint16_t char_code;
} CfKeyEv;

static struct {
  bool     running;
  uint32_t win_w;
  uint32_t win_h;
  float    mouse_x;
  float    mouse_y;
  uint8_t  mouse_btns;
  uint8_t  pending_ctrl;
  uint32_t keys_mask;
  uint16_t last_down_vk;
  uint16_t pending_vk;
  CfKeyEv  key_q[CF_KEY_Q_CAP];
  uint32_t key_q_head;
  uint32_t key_q_tail;
  int      switch_demo;
  uint8_t  preview_flags;
  bool     run_jit;
} g_win;

static void key_q_push(uint16_t key_code, uint16_t char_code) {
  uint32_t next = (g_win.key_q_tail + 1u) % CF_KEY_Q_CAP;
  if (next == g_win.key_q_head) {
    g_win.key_q_head = (g_win.key_q_head + 1u) % CF_KEY_Q_CAP;
  }
  g_win.key_q[g_win.key_q_tail].key_code = key_code;
  g_win.key_q[g_win.key_q_tail].char_code = char_code;
  g_win.key_q_tail = next;
}

static bool key_q_pop(uint16_t *key_code, uint16_t *char_code) {
  if (g_win.key_q_head == g_win.key_q_tail) return false;
  *key_code  = g_win.key_q[g_win.key_q_head].key_code;
  *char_code = g_win.key_q[g_win.key_q_head].char_code;
  g_win.key_q_head = (g_win.key_q_head + 1u) % CF_KEY_Q_CAP;
  return true;
}

static uint32_t vk_to_key_bit(WPARAM wp) {
  switch (wp) {
    case VK_LEFT:    return 1u << 0;
    case VK_RIGHT:   return 1u << 1;
    case VK_UP:      return 1u << 2;
    case VK_DOWN:    return 1u << 3;
    case VK_SPACE:   return 1u << 4;
    case VK_RETURN:  return 1u << 5;
    case VK_SHIFT:   return 1u << 6;
    case VK_CONTROL: return 1u << 7;
    case 'W':        return 1u << 8;
    case 'A':        return 1u << 9;
    case 'S':        return 1u << 10;
    case 'D':        return 1u << 11;
    case 'Z':        return 1u << 12;
    case 'X':        return 1u << 13;
    default:         return 0u;
  }
}

static uint32_t poll_async_keys_mask(HWND hwnd) {
  if (GetForegroundWindow() != hwnd) return 0u;
  uint32_t m = 0u;
  if (GetAsyncKeyState(VK_LEFT)    & 0x8000) m |= (1u << 0);
  if (GetAsyncKeyState(VK_RIGHT)   & 0x8000) m |= (1u << 1);
  if (GetAsyncKeyState(VK_UP)      & 0x8000) m |= (1u << 2);
  if (GetAsyncKeyState(VK_DOWN)    & 0x8000) m |= (1u << 3);
  if (GetAsyncKeyState(VK_SPACE)   & 0x8000) m |= (1u << 4);
  if (GetAsyncKeyState(VK_RETURN)  & 0x8000) m |= (1u << 5);
  if (GetAsyncKeyState(VK_SHIFT)   & 0x8000) m |= (1u << 6);
  if (GetAsyncKeyState(VK_CONTROL) & 0x8000) m |= (1u << 7);
  if (GetAsyncKeyState('W')        & 0x8000) m |= (1u << 8);
  if (GetAsyncKeyState('A')        & 0x8000) m |= (1u << 9);
  if (GetAsyncKeyState('S')        & 0x8000) m |= (1u << 10);
  if (GetAsyncKeyState('D')        & 0x8000) m |= (1u << 11);
  if (GetAsyncKeyState('Z')        & 0x8000) m |= (1u << 12);
  if (GetAsyncKeyState('X')        & 0x8000) m |= (1u << 13);
  return m;
}

static LRESULT CALLBACK cf_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_CLOSE:
    case WM_DESTROY:
      g_win.running = false;
      PostQuitMessage(0);
      return 0;
    case WM_KILLFOCUS:
      g_win.keys_mask = 0u;
      return 0;
    case WM_SIZE:
      g_win.win_w = LOWORD(lp);
      g_win.win_h = HIWORD(lp);
      cf_d3d11_resize(g_win.win_w, g_win.win_h);
      return 0;
    case WM_MOUSEMOVE:
      g_win.mouse_x = (float)GET_X_LPARAM(lp);
      g_win.mouse_y = (float)GET_Y_LPARAM(lp);
      return 0;
    case WM_LBUTTONDOWN:
      g_win.mouse_btns |= 1u;
      SetCapture(hwnd);
      return 0;
    case WM_LBUTTONUP:
      g_win.mouse_btns &= (uint8_t)~1u;
      ReleaseCapture();
      return 0;
    case WM_KEYDOWN: {
      uint32_t kb = vk_to_key_bit(wp);
      if (kb) g_win.keys_mask |= kb;
      bool ctrl_down = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
      g_win.last_down_vk = (uint16_t)(wp & 0xFFFFu);

      if (wp == VK_ESCAPE) {
        g_win.running = false;
        PostQuitMessage(0);
        return 0;
      }
      /* Function keys F1-F6 switch Demos 0-5 (never collide with TextField typing!) */
      if (wp >= VK_F1 && wp <= VK_F6) {
        g_win.switch_demo = (int)(wp - VK_F1);
        return 0;
      }
      if (wp == VK_F7) {
        uint8_t upper = (uint8_t)(g_win.preview_flags & 0xFCu);
        uint8_t sym = (uint8_t)(g_win.preview_flags & 0x03u);
        sym = (sym == 0u) ? 1u : ((sym == 1u) ? 3u : 0u);
        g_win.preview_flags = (uint8_t)(upper | sym);
        g_win.pending_ctrl |= 0x08u;
        return 0;
      }
      if (wp == VK_F8)  { g_win.run_jit = true; return 0; }
      if (wp == VK_F9)  { g_win.pending_ctrl |= 0x08u; return 0; }
      if (wp == VK_F10) { g_win.pending_ctrl |= 0x01u; return 0; }
      if (wp == VK_F11) { g_win.pending_ctrl |= 0x04u; return 0; }
      if (wp == VK_F12) { g_win.pending_ctrl |= 0x02u; return 0; }

      if (ctrl_down) {
        if (wp == 'P') { g_win.pending_ctrl |= 0x01u; return 0; }
        if (wp == 'R') { g_win.pending_ctrl |= 0x08u; return 0; }
        if (wp == 'J') { g_win.run_jit = true; return 0; }
        if (wp >= '1' && wp <= '6') { g_win.switch_demo = (int)(wp - '1'); return 0; }
        if (wp == 'A') {
          /* Ctrl+A -> Select All in focused TextField */
          key_q_push(65u, 0u);
          return 0;
        }
      }

      /* Navigation & editing keys forwarded directly to TextField / KeyboardEvent */
      if (wp == VK_BACK || wp == VK_DELETE || wp == VK_RETURN ||
          wp == VK_LEFT || wp == VK_RIGHT || wp == VK_HOME || wp == VK_END) {
        key_q_push((uint16_t)wp, 0u);
      } else {
        g_win.pending_vk = (uint16_t)(wp & 0xFFFFu);
      }
      return 0;
    }
    case WM_CHAR: {
      bool ctrl_down = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
      if (!ctrl_down && wp >= 32u && wp != 127u && wp <= 0xFFFFu) {
        key_q_push(g_win.last_down_vk, (uint16_t)wp);
        g_win.pending_vk = 0u;
      }
      return 0;
    }
    case WM_KEYUP: {
      uint32_t kb = vk_to_key_bit(wp);
      if (kb) g_win.keys_mask &= ~kb;
      return 0;
    }
    default:
      return DefWindowProcA(hwnd, msg, wp, lp);
  }
}

static const char *vm_mode_label(uint8_t m) {
  if (m == 1u) return "AVM1";
  if (m == 2u) return "AVM2";
  return "None";
}

static const char *compression_label(uint8_t c) {
  if (c == 2u) return "ZWS (LZMA)";
  if (c == 1u) return "CWS (zlib)";
  return "FWS";
}

static void headless_type_for_frame(const char *type_text, uint32_t frame_idx,
                                    uint16_t *out_key, uint16_t *out_char) {
  *out_key = 0u;
  *out_char = 0u;
  if (!type_text || frame_idx < 2u) return;
  size_t tlen = strlen(type_text);
  size_t idx = (size_t)(frame_idx - 2u);
  if (idx >= tlen) return;
  unsigned char ch = (unsigned char)type_text[idx];
  if (ch == '\b' || ch == 8u) {
    *out_key = 8u;
    *out_char = 0u;
  } else if (ch == '\r' || ch == '\n') {
    *out_key = 13u;
    *out_char = 0u;
  } else if (ch >= 32u && ch != 127u) {
    *out_key = 0u;
    *out_char = (uint16_t)ch;
  }
}

int main(int argc, char **argv) {
  const char *swf_path = NULL;
  const char *capture_path = NULL;
  const char *shader_path = NULL;
  const char *base_dir = NULL;
  const char *type_text = NULL;
  uint32_t demo_id = 0;
  bool demo_explicit = false;
  uint32_t cap_frames = 30;
  bool frames_explicit = false;
  bool jit_bench = false;
  bool headless_bench = false;
  bool list_symbols = false;
  bool offline = false;
  bool play_mode = false;
  uint8_t preview_flags = CF_FLAG_DIAG_WARN;
  uint32_t width = 960;
  uint32_t height = 600;
  float cap_mx = -1000.0f, cap_my = -1000.0f;
  uint8_t cap_mbtn = 0;
  uint32_t cap_keys = 0u;
  CfSchedClick sched_clicks[CF_MAX_SCHED_CLICKS];
  uint32_t sched_click_count = 0u;
  CfSchedKey sched_keys[CF_MAX_SCHED_KEYS];
  uint32_t sched_key_count = 0u;

  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--demo") == 0 && i + 1 < argc) {
      int v = atoi(argv[++i]);
      if (v < 0) v = 0;
      if (v > 5) v = 5;
      demo_id = (uint32_t)v;
      demo_explicit = true;
      swf_path = NULL;
    } else if (strcmp(argv[i], "--swf") == 0 && i + 1 < argc) {
      swf_path = argv[++i];
    } else if (strcmp(argv[i], "--capture") == 0 && i + 1 < argc) {
      capture_path = argv[++i];
    } else if (strcmp(argv[i], "--shader") == 0 && i + 1 < argc) {
      shader_path = argv[++i];
    } else if (strcmp(argv[i], "--base-dir") == 0 && i + 1 < argc) {
      base_dir = argv[++i];
    } else if (strcmp(argv[i], "--type") == 0 && i + 1 < argc) {
      type_text = argv[++i];
    } else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
      cap_frames = (uint32_t)atoi(argv[++i]);
      if (cap_frames == 0) cap_frames = 1;
      frames_explicit = true;
    } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
      width = (uint32_t)atoi(argv[++i]);
    } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
      height = (uint32_t)atoi(argv[++i]);
    } else if (strcmp(argv[i], "--mouse") == 0 && i + 3 < argc) {
      cap_mx = (float)atof(argv[++i]);
      cap_my = (float)atof(argv[++i]);
      cap_mbtn = (uint8_t)atoi(argv[++i]);
    } else if (strcmp(argv[i], "--keys") == 0 && i + 1 < argc) {
      cap_keys = (uint32_t)strtoul(argv[++i], NULL, 0);
    } else if (strcmp(argv[i], "--preview-symbols") == 0) {
      preview_flags |= CF_FLAG_PREVIEW_SYMBOLS;
    } else if (strcmp(argv[i], "--fit-stage") == 0) {
      preview_flags |= (uint8_t)(CF_FLAG_PREVIEW_SYMBOLS | CF_FLAG_FIT_STAGE);
    } else if (strcmp(argv[i], "--no-diag") == 0) {
      preview_flags = (uint8_t)(preview_flags & ~(CF_FLAG_DIAG_WARN | CF_FLAG_DIAG_VERBOSE));
    } else if (strcmp(argv[i], "--trace-verbose") == 0) {
      preview_flags |= (uint8_t)(CF_FLAG_DIAG_WARN | CF_FLAG_DIAG_VERBOSE);
    } else if (strcmp(argv[i], "--play") == 0) {
      play_mode = true;
    } else if (strcmp(argv[i], "--click") == 0 && i + 1 < argc) {
      CfSchedClick sc;
      if (parse_sched_click(argv[++i], &sc)) {
        if (sched_click_count < CF_MAX_SCHED_CLICKS) {
          sched_clicks[sched_click_count++] = sc;
        } else {
          fprintf(stderr, "CleverFlash: ignoring extra --click (max %u)\n", CF_MAX_SCHED_CLICKS);
        }
        play_mode = true;
      } else {
        fprintf(stderr, "CleverFlash: invalid --click '%s' (expected F,X,Y)\n", argv[i]);
      }
    } else if (strcmp(argv[i], "--key-at") == 0 && i + 1 < argc) {
      CfSchedKey sk;
      if (parse_sched_key(argv[++i], &sk)) {
        if (sched_key_count < CF_MAX_SCHED_KEYS) {
          sched_keys[sched_key_count++] = sk;
        } else {
          fprintf(stderr, "CleverFlash: ignoring extra --key-at (max %u)\n", CF_MAX_SCHED_KEYS);
        }
      } else {
        fprintf(stderr, "CleverFlash: invalid --key-at '%s' (expected F,MASK)\n", argv[i]);
      }
    } else if (strcmp(argv[i], "--list-symbols") == 0) {
      list_symbols = true;
    } else if (strcmp(argv[i], "--offline") == 0) {
      offline = true;
    } else if (strcmp(argv[i], "--jit-bench") == 0) {
      jit_bench = true;
    } else if (strcmp(argv[i], "--bench") == 0) {
      headless_bench = true;
    } else if (argv[i][0] != '-') {
      swf_path = argv[i];
    }
  }

  bool is_headless = (capture_path != NULL) || headless_bench || jit_bench || list_symbols;
  cf_io_init(base_dir, offline, is_headless);

  CfSession sess;
  memset(&sess, 0, sizeof(sess));

  /* Pure --list-symbols CLI mode (without GPU capture/bench/jit) */
  if (list_symbols && !capture_path && !headless_bench && !jit_bench) {
    bool loaded = swf_path ? session_load_file(&sess, swf_path, base_dir != NULL)
                           : session_load_demo(&sess, demo_id);
    if (!loaded) { cf_io_shutdown(); return 1; }
    session_print_symbols(&sess);
    session_free(&sess);
    cf_io_shutdown();
    return 0;
  }

  /* Pure headless --jit-bench (without --capture/--bench) */
  if (jit_bench && !capture_path && !headless_bench) {
    bool has_sess = false;
    if (swf_path) {
      if (!session_load_file(&sess, swf_path, base_dir != NULL)) { cf_io_shutdown(); return 1; }
      has_sess = true;
    } else if (demo_explicit) {
      if (!session_load_demo(&sess, demo_id)) { cf_io_shutdown(); return 1; }
      has_sess = true;
    }
    if (has_sess && list_symbols) session_print_symbols(&sess);

    if (has_sess && frames_explicit) {
      CfTelemetry tel;
      memset(&tel, 0, sizeof(tel));
      double cpu_sum = 0.0;
      uint64_t total_audio = 0u;
      uint64_t total_io = 0u;
      for (uint32_t f = 0; f < cap_frames; f++) {
        double cm = 0.0, gm = 0.0;
        uint32_t alen = 0u, iolen = 0u;
        uint16_t kcode = 0u, ccode = 0u;
        headless_type_for_frame(type_text, f, &kcode, &ccode);
        float step_mx = cap_mx, step_my = cap_my;
        uint8_t step_mbtn = cap_mbtn;
        uint32_t step_keys = cap_keys;
        headless_resolve_input(f, cap_mx, cap_my, cap_mbtn, cap_keys,
                               sched_clicks, sched_click_count,
                               sched_keys, sched_key_count,
                               &step_mx, &step_my, &step_mbtn, &step_keys);
        float step_dt = 16.6667f;
        uint8_t ctrl = 0u;
        headless_step_timing(f, play_mode, &tel, &step_dt, &ctrl);
        if (!session_step(&sess, step_dt, step_mx, step_my, step_mbtn, ctrl, step_keys,
                          kcode, ccode, preview_flags,
                          false, false, false, &tel, &alen, &iolen, &cm, &gm)) {
          fprintf(stderr, "CleverFlash: headless step failed on frame %u\n", f);
          session_free(&sess);
          cf_io_shutdown();
          return 1;
        }
        cpu_sum += cm;
        total_audio += alen;
        total_io += iolen;
      }
      printf("Headless Run : %s | %u frames (avg %.2f ms/f) | VM %s (%u ops, %u traces) | Filters %u | Stage3D %u | ChildSWF %u | IO %llu B | Audio %llu B\n",
             sess.label, cap_frames, cpu_sum / (double)cap_frames,
             vm_mode_label(tel.vm_mode), tel.vm_ops_executed, tel.vm_trace_count,
             tel.filter_pass_count, tel.stage3d_draw_calls, tel.child_swf_count,
             (unsigned long long)total_io, (unsigned long long)total_audio);
    }

    bool ok = run_jit_bench(has_sess ? &sess : NULL);
    session_free(&sess);
    cf_io_shutdown();
    return ok ? 0 : 1;
  }

  /* Headless GPU capture or GPU benchmark (audio intentionally skipped!) */
  if (capture_path || headless_bench) {
    if (!cf_d3d11_init(NULL, width, height, shader_path)) { cf_io_shutdown(); return 1; }
    bool loaded = swf_path ? session_load_file(&sess, swf_path, base_dir != NULL)
                           : session_load_demo(&sess, demo_id);
    if (!loaded) { cf_d3d11_shutdown(); cf_io_shutdown(); return 1; }
    if (list_symbols) session_print_symbols(&sess);

    CfTelemetry tel;
    memset(&tel, 0, sizeof(tel));
    double cpu_sum = 0.0, gpu_sum = 0.0;
    double first_cpu = 0.0, first_gpu = 0.0;
    uint32_t last_audio_len = 0u;
    uint64_t total_audio_bytes = 0u;
    uint64_t total_io_out_bytes = 0u;

    for (uint32_t f = 0; f < cap_frames; f++) {
      double cm = 0.0, gm = 0.0;
      uint32_t alen = 0u, iolen = 0u;
      uint16_t kcode = 0u, ccode = 0u;
      headless_type_for_frame(type_text, f, &kcode, &ccode);
      float step_mx = cap_mx, step_my = cap_my;
      uint8_t step_mbtn = cap_mbtn;
      uint32_t step_keys = cap_keys;
      headless_resolve_input(f, cap_mx, cap_my, cap_mbtn, cap_keys,
                             sched_clicks, sched_click_count,
                             sched_keys, sched_key_count,
                             &step_mx, &step_my, &step_mbtn, &step_keys);
      float step_dt = 16.6667f;
      uint8_t ctrl = 0u;
      headless_step_timing(f, play_mode, &tel, &step_dt, &ctrl);
      if (!session_step(&sess, step_dt, step_mx, step_my, step_mbtn, ctrl, step_keys,
                        kcode, ccode, preview_flags,
                        true, false, false, &tel, &alen, &iolen, &cm, &gm)) {
        fprintf(stderr, "CleverFlash: step failed on frame %u\n", f);
        session_free(&sess);
        cf_d3d11_shutdown();
        cf_io_shutdown();
        return 1;
      }
      last_audio_len = alen;
      total_audio_bytes += alen;
      total_io_out_bytes += iolen;
      if (f == 0) { first_cpu = cm; first_gpu = gm; }
      else { cpu_sum += cm; gpu_sum += gm; }
    }

    if (capture_path && !cf_d3d11_save_bmp(capture_path)) {
      fprintf(stderr, "CleverFlash: failed to save BMP '%s'\n", capture_path);
      session_free(&sess);
      cf_d3d11_shutdown();
      cf_io_shutdown();
      return 1;
    }

    double ws_mb = 0.0, priv_mb = 0.0;
    cf_query_memory_mb(&ws_mb, &priv_mb);
    CfIoStats iost;
    cf_io_get_stats(&iost);
    uint32_t steady_n = (cap_frames > 1) ? (cap_frames - 1) : 1;
    double avg_cpu = (cap_frames > 1) ? (cpu_sum / (double)steady_n) : first_cpu;
    double avg_gpu = (cap_frames > 1) ? (gpu_sum / (double)steady_n) : first_gpu;

    printf("=== CleverFlash v%u.%u.%u Headless GPU Capture ===\n",
           (cfVersion() >> 16) & 0xFFu, (cfVersion() >> 8) & 0xFFu, cfVersion() & 0xFFu);
    printf("Source       : %s (%zu B raw -> %zu B body, %zu B meta)\n",
           sess.label, sess.raw_len, sess.body_len, sess.meta_len);
    printf("SWF Info     : v%u | %s | %.0fx%.0f @ %.1f fps | %u frames | %s\n",
           tel.swf_version, tel.is_avm2 ? "AVM2 (AS3)" : "AVM1 (AS1/2)",
           tel.stage_w, tel.stage_h, tel.frame_rate, tel.total_frames,
           compression_label(tel.compression));
    printf("Dictionary   : %u shapes (%u cached), %u bitmaps (%u cached), %u sprites\n",
           tel.swf_shapes_total, tel.cached_shapes,
           tel.swf_bitmaps_total, tel.cached_textures, tel.swf_sprites_total);
    printf("Scripts      : %u AVM1 tags | %u AVM2 DoABC blocks\n",
           tel.avm1_tag_count, tel.avm2_abc_count);
    printf("VM           : %s | ops=%u | traces=%u\n",
           vm_mode_label(tel.vm_mode), tel.vm_ops_executed, tel.vm_trace_count);
    printf("v0.4.0 GPU/IO: filterPassCount=%u | stage3dDrawCalls=%u | audioCh=%u | audioLen=%u B (total %llu B)\n",
           tel.filter_pass_count, tel.stage3d_draw_calls, tel.audio_active_channels,
           last_audio_len, (unsigned long long)total_audio_bytes);
    printf("v0.4.0 HostIO: childSwfCount=%u | pendingIo=%u | ioOutTotal=%llu B | http=%u file=%u lsoLoad=%u lsoSave=%u sockEv=%u ext=%u nav=%u\n",
           tel.child_swf_count, tel.pending_io_count, (unsigned long long)total_io_out_bytes,
           iost.http_reqs, iost.file_reqs, iost.lso_loads, iost.lso_saves,
           iost.sock_events, iost.ext_calls, iost.nav_urls);
    printf("Frame %3u/%-3u: %u nodes | %u draw calls | %u tris | %u quadratic curves\n",
           tel.cur_frame + 1u, tel.total_frames, tel.active_nodes,
           tel.draw_calls, tel.visible_tris, tel.visible_curves);
    printf("Timing       : load %.2f ms | frame0 CPU %.2f ms / GPU %.2f ms | steady CPU %.2f ms / GPU %.2f ms\n",
           sess.load_ms, first_cpu, first_gpu, avg_cpu, avg_gpu);
    printf("Memory       : WorkingSet %.2f MB | Private %.2f MB | LRU %.1f KB (peak %.1f KB, evict %u) | State %u B\n",
           ws_mb, priv_mb, (double)tel.lru_used_bytes / 1024.0,
           (double)tel.lru_peak_bytes / 1024.0, tel.lru_evictions, tel.state_bytes_len);
    if (capture_path) {
      printf("Screenshot   : %s (%ux%u 4x MSAA)\n", capture_path, width, height);
    }

    bool jit_ok = true;
    if (jit_bench) {
      jit_ok = run_jit_bench(&sess);
    }

    session_free(&sess);
    cf_d3d11_shutdown();
    cf_io_shutdown();
    return jit_ok ? 0 : 1;
  }

  /* Interactive Win32 Desktop Window (with native winmm 44100 Hz stereo PCM audio & CFIO v1) */
  WNDCLASSEXA wc;
  memset(&wc, 0, sizeof(wc));
  wc.cbSize = sizeof(wc);
  wc.style = CS_HREDRAW | CS_VREDRAW;
  wc.lpfnWndProc = cf_wndproc;
  wc.hInstance = GetModuleHandleA(NULL);
  wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
  wc.lpszClassName = "CleverFlashWindow";
  RegisterClassExA(&wc);

  RECT rc = { 0, 0, (LONG)width, (LONG)height };
  AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
  HWND hwnd = CreateWindowExA(0, wc.lpszClassName, "CleverFlash v0.4.0 (D3D11 + CFIO + Filters + Stage3D + Audio)",
                              WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                              CW_USEDEFAULT, CW_USEDEFAULT,
                              rc.right - rc.left, rc.bottom - rc.top,
                              NULL, NULL, wc.hInstance, NULL);
  if (!hwnd) { cf_io_shutdown(); return 1; }

  memset(&g_win, 0, sizeof(g_win));
  g_win.running = true;
  g_win.win_w = width;
  g_win.win_h = height;
  g_win.switch_demo = -1;
  g_win.preview_flags = preview_flags;
  g_win.run_jit = false;

  if (!cf_d3d11_init(hwnd, width, height, shader_path)) { cf_io_shutdown(); return 1; }
  cf_audio_init();

  bool loaded = swf_path ? session_load_file(&sess, swf_path, base_dir != NULL)
                         : session_load_demo(&sess, demo_id);
  if (!loaded) { cf_audio_shutdown(); cf_d3d11_shutdown(); cf_io_shutdown(); return 1; }

  double last_ms = cf_now_ms();
  double hud_ms = last_ms;
  uint32_t fps_frames = 0;

  while (g_win.running) {
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
      if (msg.message == WM_QUIT) g_win.running = false;
      TranslateMessage(&msg);
      DispatchMessageA(&msg);
    }
    if (!g_win.running) break;

    if (g_win.switch_demo >= 0) {
      session_load_demo(&sess, (uint32_t)g_win.switch_demo);
      g_win.switch_demo = -1;
    }
    if (g_win.run_jit) {
      g_win.run_jit = false;
      run_jit_bench(&sess);
    }

    double now = cf_now_ms();
    double dt_ms = now - last_ms;
    if (dt_ms < 0.0) dt_ms = 0.0;
    if (dt_ms > 200.0) dt_ms = 200.0;
    float dt = (float)dt_ms;
    last_ms = now;

    uint8_t ctrl = g_win.pending_ctrl;
    g_win.pending_ctrl = 0;
    if ((ctrl & 0x08u) != 0u) {
      cf_audio_reset();
    }

    /* Map window coordinates -> letterboxed stage coordinates */
    CfTelemetry tel;
    memset(&tel, 0, sizeof(tel));
    static float last_sw = 800.0f, last_sh = 500.0f;
    float sx = (float)g_win.win_w / last_sw;
    float sy = (float)g_win.win_h / last_sh;
    float sc = (sx < sy) ? sx : sy;
    float ox = ((float)g_win.win_w - last_sw * sc) * 0.5f;
    float oy = ((float)g_win.win_h - last_sh * sc) * 0.5f;
    float st_mx = (g_win.mouse_x - ox) / (sc > 0.001f ? sc : 1.0f);
    float st_my = (g_win.mouse_y - oy) / (sc > 0.001f ? sc : 1.0f);

    uint16_t step_key = 0u, step_char = 0u;
    if (!key_q_pop(&step_key, &step_char)) {
      step_key = g_win.pending_vk;
      g_win.pending_vk = 0u;
    }

    double cm = 0.0, gm = 0.0;
    uint32_t alen = 0u, iolen = 0u;
    uint32_t live_keys = g_win.keys_mask | poll_async_keys_mask(hwnd);
    session_step(&sess, dt, st_mx, st_my, g_win.mouse_btns, ctrl, live_keys,
                 step_key, step_char, g_win.preview_flags,
                 true, true, true, &tel, &alen, &iolen, &cm, &gm);
    if (tel.stage_w > 1.0f) last_sw = tel.stage_w;
    if (tel.stage_h > 1.0f) last_sh = tel.stage_h;

    fps_frames++;
    if (now - hud_ms >= 350.0) {
      double fps = (double)fps_frames * 1000.0 / (now - hud_ms);
      double ws_mb = 0.0, priv_mb = 0.0;
      cf_query_memory_mb(&ws_mb, &priv_mb);
      char title[360];
      snprintf(title, sizeof(title),
               "CleverFlash v0.4 | %s | v%u %s | F %u/%u | %.0f FPS | RAM %.1f MB | Draws %u | Filt %u | S3D %u | Child %u | IO %u | Aud %u | VM %s (%u ops)",
               sess.label, tel.swf_version, tel.is_avm2 ? "AVM2" : "AVM1",
               tel.cur_frame + 1u, tel.total_frames, fps,
               ws_mb, tel.draw_calls, tel.filter_pass_count, tel.stage3d_draw_calls,
               tel.child_swf_count, tel.pending_io_count,
               tel.audio_active_channels, vm_mode_label(tel.vm_mode), tel.vm_ops_executed);
      SetWindowTextA(hwnd, title);
      hud_ms = now;
      fps_frames = 0;
    }
  }

  session_free(&sess);
  cf_audio_shutdown();
  cf_d3d11_shutdown();
  cf_io_shutdown();
  DestroyWindow(hwnd);
  return 0;
}
