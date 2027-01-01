/*
 * CleverFlash v1.0.0 — Native Desktop Win32 + D3D11 Player, CFIO v1, Audio & JIT CLI
 * (host/src/cf_main.c)
 *
 * Usage:
 *   CleverFlash.exe [file.swf | https://... | --swf src]     Interactive player (default: Welcome screen)
 *   CleverFlash.exe --demo <0..5>                            Run built-in SWF showcase (5=Phase 6 Full)
 *   CleverFlash.exe [src] --preview-symbols [--fit-stage]    Auto-instantiate SymbolClass & center on stage
 *   CleverFlash.exe [src] --list-symbols                     Print exported SymbolClass `charId:Name` list
 *   CleverFlash.exe [src] --capture out.bmp [--frames 30] [--width 960] [--height 600]
 *                   [--play] [--click F,X,Y] [--key-at F,MASK]
 *                   [--no-diag] [--trace-verbose]
 *                   [--mouse X Y BTN] [--keys MASK] [--type TEXT]
 *                   [--base-dir DIR] [--offline]             Headless 4x MSAA GPU render + telemetry report
 *   CleverFlash.exe [src] --jit-bench [--frames N]           ABC->WASM 1.0 JIT compiler & real-SWF scan report
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "cf_host.h"

#include <windows.h>
#include <windowsx.h>
#include <commdlg.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Generated Pure-CleverLang C ABI ---- */
extern uint32_t cfVersion(void);
extern uint8_t *cfGenerateDemoSwf(uint32_t sceneId);
extern uint32_t cfSessionCreate(const uint8_t *restrict rawSwf, uint64_t rawSwf_len);
extern uint8_t *cfSessionLastError(void);
extern uint8_t *cfSessionStep(
  uint32_t sessionId,
  uint32_t dtMsBits, uint32_t mouseXBits, uint32_t mouseYBits,
  uint8_t mouseButtons, uint8_t ctrlFlags,
  uint32_t keysMask, uint16_t lastKeyCode, uint16_t lastCharCode,
  const uint8_t *restrict ioInBytes, uint64_t ioInBytes_len,
  uint8_t previewFlags);
extern uint8_t *cfSessionInspectSymbols(uint32_t sessionId);
extern uint8_t *cfSessionGetBody(uint32_t sessionId);
extern uint8_t *cfSessionGetMeta(uint32_t sessionId);
extern void     cfSessionDestroy(uint32_t sessionId);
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

static float read_f32_le(const uint8_t *p) {
  uint32_t u = read_u32_le(p);
  float f = 0.0f;
  memcpy(&f, &u, sizeof(f));
  return f;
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

/* ---- Persistent In-Memory SWF Session (Zero Per-Frame State Serialization) ---- */

typedef struct {
  uint32_t handle;
  size_t   meta_len;
  size_t   body_len;
  double   load_ms;
  size_t   raw_len;
  char     label[256];
} CfSession;

static void session_free(CfSession *s) {
  if (s->handle != 0u) {
    cfSessionDestroy(s->handle);
    s->handle = 0u;
  }
  s->meta_len = 0u;
  s->body_len = 0u;
}

/* ---- Runtime GPU Backend Dispatcher (wgpu-native preferred, D3D11 fallback) ---- */

#ifdef CF_HAVE_WGPU
static bool g_use_wgpu = false;
#endif

static bool cf_gpu_init(HINSTANCE hInst, HWND hwnd_or_null, uint32_t width, uint32_t height,
                        const char *shader_path, const char *backend_pref) {
#ifdef CF_HAVE_WGPU
  g_use_wgpu = false;
  /* On Windows, native Direct3D 11 uses ~6x less RAM and lower GPU overhead than
   * wgpu-native's Vulkan/DX12 allocator on integrated GPUs, so default (`auto`)
   * prefers D3D11 with `--backend wgpu` opt-in (or automatic fallback if D3D11 fails). */
  bool force_wgpu = (backend_pref && _stricmp(backend_pref, "wgpu") == 0);
  bool force_d3d11 = (backend_pref && _stricmp(backend_pref, "d3d11") == 0);
  if (force_wgpu) {
    CfWgpuSurfaceDesc sd;
    memset(&sd, 0, sizeof(sd));
    if (hwnd_or_null) {
      sd.kind = CF_WGPU_SURFACE_WIN32;
      sd.p0 = (void *)hInst;
      sd.p1 = (void *)hwnd_or_null;
    } else {
      sd.kind = CF_WGPU_SURFACE_HEADLESS;
    }
    if (cf_wgpu_init(&sd, width, height)) {
      g_use_wgpu = true;
      return true;
    }
    return false;
  }
  if (cf_d3d11_init(hwnd_or_null, width, height, shader_path)) return true;
  if (!force_d3d11) {
    fprintf(stderr, "CleverFlash: Direct3D 11 init failed, falling back to wgpu\n");
    CfWgpuSurfaceDesc sd;
    memset(&sd, 0, sizeof(sd));
    if (hwnd_or_null) {
      sd.kind = CF_WGPU_SURFACE_WIN32;
      sd.p0 = (void *)hInst;
      sd.p1 = (void *)hwnd_or_null;
    } else {
      sd.kind = CF_WGPU_SURFACE_HEADLESS;
    }
    if (cf_wgpu_init(&sd, width, height)) {
      g_use_wgpu = true;
      return true;
    }
  }
  return false;
#else
  (void)hInst; (void)backend_pref;
  return cf_d3d11_init(hwnd_or_null, width, height, shader_path);
#endif
}

static bool cf_gpu_resize(uint32_t width, uint32_t height) {
#ifdef CF_HAVE_WGPU
  if (g_use_wgpu) return cf_wgpu_resize(width, height);
#endif
  return cf_d3d11_resize(width, height);
}

static void cf_gpu_clear_resources(void) {
#ifdef CF_HAVE_WGPU
  if (g_use_wgpu) { cf_wgpu_clear_resources(); return; }
#endif
  cf_d3d11_clear_resources();
}

static bool cf_gpu_execute_cmdbuf(const uint8_t *cmd, size_t cmd_len, bool present) {
#ifdef CF_HAVE_WGPU
  if (g_use_wgpu) return cf_wgpu_execute_cmdbuf(cmd, cmd_len, present);
#endif
  return cf_d3d11_execute_cmdbuf(cmd, cmd_len, present);
}

static bool cf_gpu_save_bmp(const char *path) {
#ifdef CF_HAVE_WGPU
  if (g_use_wgpu) return cf_wgpu_save_bmp(path);
#endif
  return cf_d3d11_save_bmp(path);
}

static const char *cf_gpu_backend_label(void) {
#ifdef CF_HAVE_WGPU
  if (g_use_wgpu) return cf_wgpu_backend_label();
#endif
  return "D3D11";
}

static void cf_gpu_shutdown(void) {
#ifdef CF_HAVE_WGPU
  if (g_use_wgpu) { cf_wgpu_shutdown(); g_use_wgpu = false; return; }
#endif
  cf_d3d11_shutdown();
}

static void gui_reset_stage_input(void);

static bool session_load_bytes(CfSession *s, const uint8_t *raw, size_t raw_len, const char *label) {
  session_free(s);
  gui_reset_stage_input();
  cf_gpu_clear_resources();
  cf_audio_reset();
  cf_io_reset_sockets();
  double t0 = cf_now_ms();
  uint32_t sid = cfSessionCreate(raw, (uint64_t)raw_len);
  double t1 = cf_now_ms();
  if (sid == 0u) {
    uint8_t *err = cfSessionLastError();
    if (err) {
      fprintf(stderr, "CleverFlash load error (%s): %.*s\n", label, (int)clv_bytes_len(err), (const char *)clv_bytes_data(err));
      clv_drop(err);
    } else {
      fprintf(stderr, "CleverFlash load error (%s): session creation failed\n", label);
    }
    return false;
  }

  uint8_t *mb = cfSessionGetMeta(sid);
  uint8_t *bb = cfSessionGetBody(sid);
  s->handle = sid;
  s->meta_len = mb ? (size_t)clv_bytes_len(mb) : 0u;
  s->body_len = bb ? (size_t)clv_bytes_len(bb) : 0u;
  if (mb) clv_drop(mb);
  if (bb) clv_drop(bb);
  s->load_ms = t1 - t0;
  s->raw_len = raw_len;
  snprintf(s->label, sizeof(s->label), "%s", label);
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

static const char *g_override_swf_url = NULL;
static const char *g_override_flashvars = NULL;

static bool path_is_http_url(const char *s) {
  if (!s) return false;
  return (_strnicmp(s, "http://", 7) == 0 || _strnicmp(s, "https://", 8) == 0);
}

static bool session_load_file(CfSession *s, const char *path, bool has_explicit_base_dir) {
  uint8_t *raw = NULL;
  size_t nr = 0u;
  bool is_url = path_is_http_url(path);

  if (is_url) {
    uint16_t status = 0u;
    if (!cf_io_fetch_url(path, &raw, &nr, &status) || !raw || nr == 0u) {
      fprintf(stderr, "CleverFlash: failed to download '%s' (HTTP %u)\n", path, (unsigned)status);
      free(raw);
      return false;
    }
    if (!has_explicit_base_dir) {
      const char *q = strchr(path, '?');
      size_t plen = q ? (size_t)(q - path) : strlen(path);
      const char *last_fs = NULL;
      for (size_t i = 0u; i < plen; i++) {
        if (path[i] == '/') last_fs = path + i;
      }
      if (last_fs) {
        char base_u[1024];
        size_t bl = (size_t)(last_fs - path) + 1u;
        if (bl >= sizeof(base_u)) bl = sizeof(base_u) - 1u;
        memcpy(base_u, path, bl);
        base_u[bl] = '\0';
        cf_io_set_base_dir(base_u);
      }
    }
  } else {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "CleverFlash: cannot open '%s'\n", path); return false; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); fprintf(stderr, "CleverFlash: empty file '%s'\n", path); return false; }
    raw = (uint8_t *)malloc((size_t)sz);
    if (!raw) { fclose(f); return false; }
    nr = fread(raw, 1, (size_t)sz, f);
    fclose(f);
    if (!has_explicit_base_dir) {
      char pdir[MAX_PATH];
      derive_parent_dir(path, pdir, sizeof(pdir));
      cf_io_set_base_dir(pdir);
    }
  }

  bool ok = session_load_bytes(s, raw, nr, path);
  free(raw);
  if (ok) {
    const char *env_url = (g_override_swf_url && g_override_swf_url[0]) ? g_override_swf_url
                        : (is_url ? path : NULL);
    const char *env_fv = g_override_flashvars;
    if (!env_fv && env_url) {
      const char *q = strchr(env_url, '?');
      if (q && q[1]) env_fv = q + 1;
    }
    if (env_url || env_fv) {
      cf_io_queue_host_env_init(env_url, env_fv);
    }
  }
  return ok;
}

static void session_print_symbols(const CfSession *s) {
  if (!s || s->handle == 0u) return;
  uint8_t *res = cfSessionInspectSymbols(s->handle);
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

static void gui_append_console_line(const char *prefix, const char *line, uint32_t line_len);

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
          gui_append_console_line("", line, line_len);
        } else {
          printf("[trace] %.*s\n", (int)line_len, line);
          gui_append_console_line("[trace] ", line, line_len);
        }
      }
      start = i + 1u;
    }
  }
  fflush(stdout);
}

static void gui_update_stage_rect(float min_x, float min_y, float w, float h);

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
  uint8_t *env = cfSessionStep(
    s->handle,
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

  const uint8_t *cmd_ptr   = p + 28u + slen;
  const uint8_t *tel_ptr   = cmd_ptr + clen;
  const uint8_t *trace_ptr = tel_ptr + tlen;
  const uint8_t *audio_ptr = trace_ptr + trlen;
  const uint8_t *io_ptr    = audio_ptr + alen;

  if (clen >= 24u && read_u32_le(cmd_ptr) == 0x52474643u) {
    float s_min_x = read_f32_le(cmd_ptr + 8u);
    float s_min_y = read_f32_le(cmd_ptr + 12u);
    float s_w     = read_f32_le(cmd_ptr + 16u);
    float s_h     = read_f32_le(cmd_ptr + 20u);
    if (s_w >= 1.0f && s_h >= 1.0f) {
      gui_update_stage_rect(s_min_x, s_min_y, s_w, s_h);
    }
  }

  if (tel_out) cf_decode_telemetry(tel_ptr, tlen, tel_out);
  if (audio_len_out) *audio_len_out = alen;
  if (io_out_len_out) *io_out_len_out = iolen;
  if (trlen > 0u) print_trace_lines(trace_ptr, trlen);
  if (iolen > 0u) cf_io_process_requests(io_ptr, iolen);
  if (play_audio && alen > 0u) cf_audio_submit_pcm(audio_ptr, alen);

  bool ok = true;
  double g0 = cf_now_ms();
  if (exec_gpu) {
    ok = cf_gpu_execute_cmdbuf(cmd_ptr, clen, present);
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

  if (sess_or_null && sess_or_null->handle != 0u) {
    uint8_t *mb = cfSessionGetMeta(sess_or_null->handle);
    uint8_t *bb = cfSessionGetBody(sess_or_null->handle);
    double s0 = cf_now_ms();
    uint8_t *spkt = (mb && bb)
      ? cfJitScanSwf(clv_bytes_data(mb), clv_bytes_len(mb), clv_bytes_data(bb), clv_bytes_len(bb))
      : NULL;
    double s1 = cf_now_ms();
    if (mb) clv_drop(mb);
    if (bb) clv_drop(bb);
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

/* ---- Interactive Win32 Desktop GUI, Toolbar, HUD & Input Queue ---- */

#define CF_KEY_Q_CAP      32u
#define CF_MOUSE_Q_CAP    32u
#define CF_TOOLBAR_H      38
#define CF_HUD_H          44
#define CF_CONSOLE_H      128
#define CF_CONSOLE_CAP    16384u

#define IDI_CF_APP_ICON   101
#define ID_EDIT_URL       1001
#define ID_BTN_LOAD       1002
#define ID_BTN_OPEN       1003
#define ID_COMBO_DEMO     1004
#define ID_BTN_PLAY       1005
#define ID_BTN_STEP       1006
#define ID_BTN_RESET      1007
#define ID_BTN_MUTE       1008
#define ID_BTN_CONSOLE    1009
#define ID_BTN_CLEAR_LOG  1010
#define ID_LBL_STATUS1    1011
#define ID_LBL_STATUS2    1012
#define ID_EDIT_CONSOLE   1013

typedef struct {
  uint16_t key_code;
  uint16_t char_code;
  uint8_t  is_up;
} CfKeyEv;

typedef struct {
  float   x;
  float   y;
  uint8_t btns;
} CfMouseEv;

static struct {
  bool     running;
  HWND     main_hwnd;
  HWND     vp_hwnd;
  HWND     welcome_hwnd;
  HWND     url_hwnd;
  HWND     btn_load_hwnd;
  HWND     btn_open_hwnd;
  HWND     combo_demo_hwnd;
  HWND     btn_play_hwnd;
  HWND     btn_step_hwnd;
  HWND     btn_reset_hwnd;
  HWND     btn_mute_hwnd;
  HWND     btn_console_hwnd;
  HWND     btn_clear_log_hwnd;
  HWND     hud1_hwnd;
  HWND     hud2_hwnd;
  HWND     console_hwnd;
  WNDPROC  orig_url_proc;
  HFONT    ui_font;
  HFONT    mono_font;
  HFONT    title_font;
  HFONT    hint_font;
  HBRUSH   br_bar;
  HBRUSH   br_hud;
  HBRUSH   br_edit;
  HBRUSH   br_stage;
  bool     has_movie;
  uint32_t win_w;
  uint32_t win_h;
  uint32_t vp_w;
  uint32_t vp_h;
  float    mouse_x;
  float    mouse_y;
  uint8_t  mouse_btns;
  CfMouseEv mouse_q[CF_MOUSE_Q_CAP];
  uint32_t mouse_q_head;
  uint32_t mouse_q_tail;
  bool     has_stage_rect;
  float    stage_min_x;
  float    stage_min_y;
  float    stage_w;
  float    stage_h;
  uint8_t  pending_ctrl;
  uint32_t keys_mask;
  uint16_t last_down_vk;
  uint16_t pending_vk;
  CfKeyEv  key_q[CF_KEY_Q_CAP];
  uint32_t key_q_head;
  uint32_t key_q_tail;
  int      switch_demo;
  bool     has_pending_load;
  char     pending_load_path[2048];
  uint8_t  preview_flags;
  bool     run_jit;
  bool     muted;
  bool     show_console;
  char     status_override[384];
  char     console_buf[CF_CONSOLE_CAP];
  size_t   console_len;
  bool     console_dirty;
} g_win;

static void gui_sync_console_widget(void) {
  if (!g_win.console_hwnd || !g_win.show_console || !g_win.console_dirty) return;
  g_win.console_dirty = false;
  SetWindowTextA(g_win.console_hwnd, g_win.console_len > 0u ? g_win.console_buf : "(no trace output yet)");
  int len = GetWindowTextLengthA(g_win.console_hwnd);
  SendMessageA(g_win.console_hwnd, EM_SETSEL, (WPARAM)len, (LPARAM)len);
  SendMessageA(g_win.console_hwnd, EM_SCROLLCARET, 0, 0);
}

static void gui_clear_console(void) {
  g_win.console_len = 0u;
  g_win.console_buf[0] = '\0';
  g_win.console_dirty = true;
  gui_sync_console_widget();
}

static void gui_append_console_line(const char *prefix, const char *line, uint32_t line_len) {
  if (!g_win.main_hwnd) return;
  size_t plen = prefix ? strlen(prefix) : 0u;
  size_t add = plen + (size_t)line_len + 2u; /* \r\n */
  if (add >= CF_CONSOLE_CAP - 1u) return;
  if (g_win.console_len + add >= CF_CONSOLE_CAP - 1u) {
    /* Drop oldest ~half at a newline boundary */
    size_t cut = g_win.console_len / 2u;
    while (cut < g_win.console_len && g_win.console_buf[cut] != '\n') cut++;
    if (cut < g_win.console_len) cut++;
    size_t rem = g_win.console_len - cut;
    if (rem > 0u) memmove(g_win.console_buf, g_win.console_buf + cut, rem);
    g_win.console_len = rem;
    g_win.console_buf[rem] = '\0';
  }
  if (plen > 0u) {
    memcpy(g_win.console_buf + g_win.console_len, prefix, plen);
    g_win.console_len += plen;
  }
  if (line_len > 0u) {
    memcpy(g_win.console_buf + g_win.console_len, line, line_len);
    g_win.console_len += line_len;
  }
  g_win.console_buf[g_win.console_len++] = '\r';
  g_win.console_buf[g_win.console_len++] = '\n';
  g_win.console_buf[g_win.console_len] = '\0';
  g_win.console_dirty = true;
}

static void gui_queue_load_path(const char *raw_path) {
  if (!raw_path) return;
  while (*raw_path == ' ' || *raw_path == '\t') raw_path++;
  size_t len = strlen(raw_path);
  while (len > 0u && (raw_path[len - 1u] == ' ' || raw_path[len - 1u] == '\t' ||
                      raw_path[len - 1u] == '\r' || raw_path[len - 1u] == '\n')) {
    len--;
  }
  /* Strip surrounding quotes if pasted from Explorer "Copy as path" */
  if (len >= 2u && raw_path[0] == '"' && raw_path[len - 1u] == '"') {
    raw_path++;
    len -= 2u;
  }
  if (len == 0u) return;
  if (len >= sizeof(g_win.pending_load_path)) len = sizeof(g_win.pending_load_path) - 1u;
  memcpy(g_win.pending_load_path, raw_path, len);
  g_win.pending_load_path[len] = '\0';
  g_win.has_pending_load = true;
}

static void gui_open_file_dialog(HWND owner) {
  char path_buf[1024];
  path_buf[0] = '\0';
  OPENFILENAMEA ofn;
  memset(&ofn, 0, sizeof(ofn));
  ofn.lStructSize = (DWORD)sizeof(ofn);
  ofn.hwndOwner = owner;
  ofn.lpstrFilter = "Shockwave Flash (*.swf)\0*.swf\0All Files (*.*)\0*.*\0";
  ofn.lpstrFile = path_buf;
  ofn.nMaxFile = (DWORD)sizeof(path_buf);
  ofn.lpstrTitle = "Open SWF File";
  ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
  if (GetOpenFileNameA(&ofn) && path_buf[0]) {
    if (g_win.url_hwnd) SetWindowTextA(g_win.url_hwnd, path_buf);
    gui_queue_load_path(path_buf);
  }
}

static void gui_layout(void) {
  if (!g_win.main_hwnd) return;
  RECT cr;
  GetClientRect(g_win.main_hwnd, &cr);
  int cw = cr.right - cr.left;
  int ch = cr.bottom - cr.top;
  if (cw < 320) cw = 320;
  if (ch < 200) ch = 200;
  g_win.win_w = (uint32_t)cw;
  g_win.win_h = (uint32_t)ch;

  /* Top toolbar row */
  const int pad = 6;
  const int bh = 26;
  const int ty = (CF_TOOLBAR_H - bh) / 2;
  const int w_load = 50, w_open = 76, w_demo = 96, w_play = 70, w_step = 46, w_reset = 48, w_mute = 74, w_con = 62;
  int right_total = w_load + w_open + w_demo + w_play + w_step + w_reset + w_mute + w_con + pad * 9;
  int url_w = cw - right_total - pad;
  if (url_w < 120) url_w = 120;

  int x = pad;
  if (g_win.url_hwnd)        MoveWindow(g_win.url_hwnd, x, ty, url_w, bh, TRUE);
  x += url_w + pad;
  if (g_win.btn_load_hwnd)   MoveWindow(g_win.btn_load_hwnd, x, ty, w_load, bh, TRUE);
  x += w_load + pad;
  if (g_win.btn_open_hwnd)   MoveWindow(g_win.btn_open_hwnd, x, ty, w_open, bh, TRUE);
  x += w_open + pad;
  if (g_win.combo_demo_hwnd) MoveWindow(g_win.combo_demo_hwnd, x, ty, w_demo, 180, TRUE);
  x += w_demo + pad;
  if (g_win.btn_play_hwnd)   MoveWindow(g_win.btn_play_hwnd, x, ty, w_play, bh, TRUE);
  x += w_play + pad;
  if (g_win.btn_step_hwnd)   MoveWindow(g_win.btn_step_hwnd, x, ty, w_step, bh, TRUE);
  x += w_step + pad;
  if (g_win.btn_reset_hwnd)  MoveWindow(g_win.btn_reset_hwnd, x, ty, w_reset, bh, TRUE);
  x += w_reset + pad;
  if (g_win.btn_mute_hwnd)   MoveWindow(g_win.btn_mute_hwnd, x, ty, w_mute, bh, TRUE);
  x += w_mute + pad;
  if (g_win.btn_console_hwnd) MoveWindow(g_win.btn_console_hwnd, x, ty, w_con, bh, TRUE);

  /* Bottom HUD + optional collapsible Console drawer */
  int con_h = g_win.show_console ? CF_CONSOLE_H : 0;
  int vp_h = ch - CF_TOOLBAR_H - CF_HUD_H - con_h;
  if (vp_h < 64) vp_h = 64;
  int hud_y = CF_TOOLBAR_H + vp_h;

  if (g_win.vp_hwnd) {
    MoveWindow(g_win.vp_hwnd, 0, CF_TOOLBAR_H, cw, vp_h, TRUE);
    ShowWindow(g_win.vp_hwnd, g_win.has_movie ? SW_SHOW : SW_HIDE);
    g_win.vp_w = (uint32_t)cw;
    g_win.vp_h = (uint32_t)vp_h;
    cf_gpu_resize(g_win.vp_w, g_win.vp_h);
  }
  if (g_win.welcome_hwnd) {
    MoveWindow(g_win.welcome_hwnd, 0, CF_TOOLBAR_H, cw, vp_h, TRUE);
    ShowWindow(g_win.welcome_hwnd, g_win.has_movie ? SW_HIDE : SW_SHOW);
    if (!g_win.has_movie) InvalidateRect(g_win.welcome_hwnd, NULL, TRUE);
  }
  int clr_w = g_win.show_console ? 52 : 0;
  if (g_win.hud1_hwnd) MoveWindow(g_win.hud1_hwnd, 8, hud_y + 4, cw - 16 - clr_w, 17, TRUE);
  if (g_win.hud2_hwnd) MoveWindow(g_win.hud2_hwnd, 8, hud_y + 23, cw - 16 - clr_w, 17, TRUE);
  if (g_win.btn_clear_log_hwnd) {
    ShowWindow(g_win.btn_clear_log_hwnd, g_win.show_console ? SW_SHOW : SW_HIDE);
    if (g_win.show_console) {
      MoveWindow(g_win.btn_clear_log_hwnd, cw - clr_w - 4, hud_y + 10, 48, 24, TRUE);
    }
  }
  if (g_win.console_hwnd) {
    ShowWindow(g_win.console_hwnd, g_win.show_console ? SW_SHOW : SW_HIDE);
    if (g_win.show_console) {
      MoveWindow(g_win.console_hwnd, 0, hud_y + CF_HUD_H, cw, con_h, TRUE);
      gui_sync_console_widget();
    }
  }
  InvalidateRect(g_win.main_hwnd, NULL, TRUE);
}

static void gui_set_movie_loaded(bool loaded) {
  g_win.has_movie = loaded;
  if (g_win.welcome_hwnd) {
    ShowWindow(g_win.welcome_hwnd, loaded ? SW_HIDE : SW_SHOW);
    if (!loaded) InvalidateRect(g_win.welcome_hwnd, NULL, TRUE);
  }
  if (g_win.vp_hwnd) {
    ShowWindow(g_win.vp_hwnd, loaded ? SW_SHOW : SW_HIDE);
  }
}

static LRESULT CALLBACK cf_welcome_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_ERASEBKGND:
      return 1;
    case WM_LBUTTONDOWN:
      SetFocus(hwnd);
      return 0;
    case WM_KEYDOWN: {
      bool ctrl_down = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
      if (wp >= VK_F1 && wp <= VK_F6) {
        g_win.switch_demo = (int)(wp - VK_F1);
        return 0;
      }
      if (ctrl_down) {
        if (wp == 'L' && g_win.url_hwnd) {
          SetFocus(g_win.url_hwnd);
          SendMessageA(g_win.url_hwnd, EM_SETSEL, 0, -1);
          return 0;
        }
        if (wp == 'O') {
          gui_open_file_dialog(g_win.main_hwnd);
          return 0;
        }
      }
      return 0;
    }
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC hdc = BeginPaint(hwnd, &ps);
      RECT cr;
      GetClientRect(hwnd, &cr);
      FillRect(hdc, &cr, g_win.br_stage);
      SetBkMode(hdc, TRANSPARENT);

      HGDIOBJ old_font = SelectObject(hdc, g_win.title_font ? g_win.title_font : g_win.ui_font);
      SetTextColor(hdc, RGB(230, 237, 247));
      RECT tr = cr;
      tr.bottom -= 20;
      DrawTextA(hdc, "Clever Flash Emulator", -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

      SelectObject(hdc, g_win.hint_font ? g_win.hint_font : g_win.ui_font);
      SetTextColor(hdc, RGB(127, 151, 190));
      RECT hr = { 16, cr.bottom - 38, cr.right - 16, cr.bottom - 14 };
      DrawTextA(hdc, "Open a .swf file (Ctrl+O), drag & drop one here, enter a URL above, or choose a demo.",
                -1, &hr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

      SelectObject(hdc, old_font);
      EndPaint(hwnd, &ps);
      return 0;
    }
    default:
      return DefWindowProcA(hwnd, msg, wp, lp);
  }
}

static void gui_focus_stage(void) {
  HWND target = g_win.has_movie ? g_win.vp_hwnd : g_win.welcome_hwnd;
  if (target) SetFocus(target);
}

static LRESULT CALLBACK cf_url_edit_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_KEYDOWN && wp == VK_RETURN) {
    char buf[2048];
    GetWindowTextA(hwnd, buf, (int)sizeof(buf));
    gui_queue_load_path(buf);
    gui_focus_stage();
    return 0;
  }
  if (msg == WM_CHAR && wp == '\r') {
    return 0; /* suppress system beep on Enter */
  }
  if (msg == WM_KEYDOWN && wp == 'A' && (GetKeyState(VK_CONTROL) & 0x8000) != 0) {
    SendMessageA(hwnd, EM_SETSEL, 0, -1);
    return 0;
  }
  return CallWindowProcA(g_win.orig_url_proc, hwnd, msg, wp, lp);
}

static void gui_reset_stage_input(void) {
  g_win.mouse_q_head = 0u;
  g_win.mouse_q_tail = 0u;
  g_win.has_stage_rect = false;
  g_win.stage_min_x = 0.0f;
  g_win.stage_min_y = 0.0f;
  g_win.stage_w = 800.0f;
  g_win.stage_h = 500.0f;
}

static void gui_update_stage_rect(float min_x, float min_y, float w, float h) {
  g_win.stage_min_x = min_x;
  g_win.stage_min_y = min_y;
  g_win.stage_w = w;
  g_win.stage_h = h;
  g_win.has_stage_rect = true;
}

static void mouse_q_push(float x, float y, uint8_t btns) {
  uint32_t next = (g_win.mouse_q_tail + 1u) % CF_MOUSE_Q_CAP;
  if (next == g_win.mouse_q_head) {
    g_win.mouse_q_head = (g_win.mouse_q_head + 1u) % CF_MOUSE_Q_CAP;
  }
  g_win.mouse_q[g_win.mouse_q_tail].x = x;
  g_win.mouse_q[g_win.mouse_q_tail].y = y;
  g_win.mouse_q[g_win.mouse_q_tail].btns = btns;
  g_win.mouse_q_tail = next;
}

static bool mouse_q_pop(float *x, float *y, uint8_t *btns) {
  if (g_win.mouse_q_head == g_win.mouse_q_tail) return false;
  *x    = g_win.mouse_q[g_win.mouse_q_head].x;
  *y    = g_win.mouse_q[g_win.mouse_q_head].y;
  *btns = g_win.mouse_q[g_win.mouse_q_head].btns;
  g_win.mouse_q_head = (g_win.mouse_q_head + 1u) % CF_MOUSE_Q_CAP;
  return true;
}

static void key_q_push(uint16_t key_code, uint16_t char_code, uint8_t is_up) {
  uint32_t next = (g_win.key_q_tail + 1u) % CF_KEY_Q_CAP;
  if (next == g_win.key_q_head) {
    g_win.key_q_head = (g_win.key_q_head + 1u) % CF_KEY_Q_CAP;
  }
  g_win.key_q[g_win.key_q_tail].key_code = key_code;
  g_win.key_q[g_win.key_q_tail].char_code = char_code;
  g_win.key_q[g_win.key_q_tail].is_up = is_up;
  g_win.key_q_tail = next;
}

static bool key_q_pop(uint16_t *key_code, uint16_t *char_code, uint8_t *is_up) {
  if (g_win.key_q_head == g_win.key_q_tail) return false;
  *key_code  = g_win.key_q[g_win.key_q_head].key_code;
  *char_code = g_win.key_q[g_win.key_q_head].char_code;
  *is_up     = g_win.key_q[g_win.key_q_head].is_up;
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

static uint32_t poll_async_keys_mask(HWND vp_hwnd) {
  if (!vp_hwnd || GetFocus() != vp_hwnd) return 0u;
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

/* Dedicated D3D11 Viewport Child Window Proc (receives Flash mouse & keyboard input) */
static LRESULT CALLBACK cf_vp_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_ERASEBKGND:
      return 1;
    case WM_KILLFOCUS:
      g_win.keys_mask = 0u;
      return 0;
    case WM_MOUSEMOVE:
      g_win.mouse_x = (float)GET_X_LPARAM(lp);
      g_win.mouse_y = (float)GET_Y_LPARAM(lp);
      return 0;
    case WM_LBUTTONDOWN:
      SetFocus(hwnd);
      g_win.mouse_x = (float)GET_X_LPARAM(lp);
      g_win.mouse_y = (float)GET_Y_LPARAM(lp);
      g_win.mouse_btns |= 1u;
      mouse_q_push(g_win.mouse_x, g_win.mouse_y, g_win.mouse_btns);
      SetCapture(hwnd);
      return 0;
    case WM_LBUTTONUP:
      g_win.mouse_x = (float)GET_X_LPARAM(lp);
      g_win.mouse_y = (float)GET_Y_LPARAM(lp);
      g_win.mouse_btns &= (uint8_t)~1u;
      mouse_q_push(g_win.mouse_x, g_win.mouse_y, g_win.mouse_btns);
      ReleaseCapture();
      return 0;
    case WM_RBUTTONDOWN:
      SetFocus(hwnd);
      g_win.mouse_x = (float)GET_X_LPARAM(lp);
      g_win.mouse_y = (float)GET_Y_LPARAM(lp);
      g_win.mouse_btns |= 2u;
      mouse_q_push(g_win.mouse_x, g_win.mouse_y, g_win.mouse_btns);
      return 0;
    case WM_RBUTTONUP:
      g_win.mouse_x = (float)GET_X_LPARAM(lp);
      g_win.mouse_y = (float)GET_Y_LPARAM(lp);
      g_win.mouse_btns &= (uint8_t)~2u;
      mouse_q_push(g_win.mouse_x, g_win.mouse_y, g_win.mouse_btns);
      return 0;
    case WM_CANCELMODE:
    case WM_CAPTURECHANGED:
      if (g_win.mouse_btns != 0u) {
        g_win.mouse_btns = 0u;
        mouse_q_push(g_win.mouse_x, g_win.mouse_y, 0u);
      }
      return 0;
    case WM_KEYDOWN: {
      uint32_t kb = vk_to_key_bit(wp);
      if (kb) g_win.keys_mask |= kb;
      bool ctrl_down = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
      g_win.last_down_vk = (uint16_t)(wp & 0xFFFFu);

      if (wp == VK_ESCAPE) {
        key_q_push(27u, 27u, 0u);
        return 0;
      }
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
        if (wp == 'L') {
          if (g_win.url_hwnd) {
            SetFocus(g_win.url_hwnd);
            SendMessageA(g_win.url_hwnd, EM_SETSEL, 0, -1);
          }
          return 0;
        }
        if (wp == 'O') { gui_open_file_dialog(g_win.main_hwnd); return 0; }
        if (wp == 'P') { g_win.pending_ctrl |= 0x01u; return 0; }
        if (wp == 'R') { g_win.pending_ctrl |= 0x08u; return 0; }
        if (wp == 'J') { g_win.run_jit = true; return 0; }
        if (wp == 'A') { key_q_push(65u, 0u, 0u); return 0; }
      }

      if (wp == VK_BACK || wp == VK_DELETE || wp == VK_RETURN ||
          wp == VK_LEFT || wp == VK_RIGHT || wp == VK_HOME || wp == VK_END) {
        key_q_push((uint16_t)wp, 0u, 0u);
      } else {
        g_win.pending_vk = (uint16_t)(wp & 0xFFFFu);
      }
      return 0;
    }
    case WM_CHAR: {
      bool ctrl_down = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
      if (!ctrl_down && wp >= 32u && wp != 127u && wp <= 0xFFFFu) {
        key_q_push(g_win.last_down_vk, (uint16_t)wp, 0u);
        g_win.pending_vk = 0u;
      }
      return 0;
    }
    case WM_KEYUP: {
      uint32_t kb = vk_to_key_bit(wp);
      if (kb) g_win.keys_mask &= ~kb;
      if (wp != VK_SHIFT && wp != VK_CONTROL && wp != VK_MENU) {
        key_q_push((uint16_t)(wp & 0xFFFFu), 0u, 1u);
      }
      return 0;
    }
    default:
      return DefWindowProcA(hwnd, msg, wp, lp);
  }
}

/* Main Frame Window Proc (toolbar, HUD, console, drag-and-drop, resize) */
static LRESULT CALLBACK cf_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_CLOSE:
    case WM_DESTROY:
      g_win.running = false;
      PostQuitMessage(0);
      return 0;
    case WM_SIZE:
      gui_layout();
      return 0;
    case WM_DROPFILES: {
      HDROP hd = (HDROP)wp;
      char path_buf[1024];
      if (DragQueryFileA(hd, 0, path_buf, (UINT)sizeof(path_buf)) > 0) {
        if (g_win.url_hwnd) SetWindowTextA(g_win.url_hwnd, path_buf);
        gui_queue_load_path(path_buf);
      }
      DragFinish(hd);
      return 0;
    }
    case WM_COMMAND: {
      int cid = LOWORD(wp);
      int code = HIWORD(wp);
      if (cid == ID_BTN_LOAD && code == BN_CLICKED) {
        char buf[2048];
        if (g_win.url_hwnd) {
          GetWindowTextA(g_win.url_hwnd, buf, (int)sizeof(buf));
          gui_queue_load_path(buf);
        }
        gui_focus_stage();
        return 0;
      }
      if (cid == ID_BTN_OPEN && code == BN_CLICKED) {
        gui_open_file_dialog(hwnd);
        gui_focus_stage();
        return 0;
      }
      if (cid == ID_COMBO_DEMO && code == CBN_SELCHANGE) {
        int sel = (int)SendMessageA(g_win.combo_demo_hwnd, CB_GETCURSEL, 0, 0);
        if (sel >= 1 && sel <= 6) {
          g_win.switch_demo = sel - 1;
        }
        gui_focus_stage();
        return 0;
      }
      if (cid == ID_BTN_PLAY && code == BN_CLICKED) {
        g_win.pending_ctrl |= 0x01u;
        gui_focus_stage();
        return 0;
      }
      if (cid == ID_BTN_STEP && code == BN_CLICKED) {
        g_win.pending_ctrl |= 0x02u;
        gui_focus_stage();
        return 0;
      }
      if (cid == ID_BTN_RESET && code == BN_CLICKED) {
        g_win.pending_ctrl |= 0x08u;
        gui_focus_stage();
        return 0;
      }
      if (cid == ID_BTN_MUTE && code == BN_CLICKED) {
        g_win.muted = !g_win.muted;
        if (g_win.muted) cf_audio_reset();
        SetWindowTextA(g_win.btn_mute_hwnd, g_win.muted ? "Audio: Off" : "Audio: On");
        gui_focus_stage();
        return 0;
      }
      if (cid == ID_BTN_CONSOLE && code == BN_CLICKED) {
        g_win.show_console = !g_win.show_console;
        SetWindowTextA(g_win.btn_console_hwnd, g_win.show_console ? "Console-" : "Console");
        gui_layout();
        gui_focus_stage();
        return 0;
      }
      if (cid == ID_BTN_CLEAR_LOG && code == BN_CLICKED) {
        gui_clear_console();
        gui_focus_stage();
        return 0;
      }
      break;
    }
    case WM_CTLCOLORSTATIC: {
      HDC hdc = (HDC)wp;
      HWND ctl = (HWND)lp;
      if (ctl == g_win.hud1_hwnd) {
        SetTextColor(hdc, RGB(126, 231, 135));
        SetBkColor(hdc, RGB(13, 18, 32));
        return (LRESULT)g_win.br_hud;
      }
      if (ctl == g_win.hud2_hwnd) {
        SetTextColor(hdc, RGB(154, 177, 212));
        SetBkColor(hdc, RGB(13, 18, 32));
        return (LRESULT)g_win.br_hud;
      }
      if (ctl == g_win.console_hwnd) {
        SetTextColor(hdc, RGB(201, 216, 240));
        SetBkColor(hdc, RGB(9, 13, 24));
        return (LRESULT)g_win.br_edit;
      }
      break;
    }
    case WM_CTLCOLOREDIT: {
      HDC hdc = (HDC)wp;
      SetTextColor(hdc, RGB(230, 237, 247));
      SetBkColor(hdc, RGB(9, 13, 24));
      return (LRESULT)g_win.br_edit;
    }
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC hdc = BeginPaint(hwnd, &ps);
      RECT cr;
      GetClientRect(hwnd, &cr);
      RECT top_r = { 0, 0, cr.right, CF_TOOLBAR_H };
      FillRect(hdc, &top_r, g_win.br_bar);
      int con_h = g_win.show_console ? CF_CONSOLE_H : 0;
      RECT hud_r = { 0, cr.bottom - CF_HUD_H - con_h, cr.right, cr.bottom - con_h };
      FillRect(hdc, &hud_r, g_win.br_hud);
      EndPaint(hwnd, &ps);
      return 0;
    }
    default:
      break;
  }
  return DefWindowProcA(hwnd, msg, wp, lp);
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

static void cf_attach_parent_console_if_needed(void) {
  HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
  DWORD outType = (hOut && hOut != INVALID_HANDLE_VALUE) ? GetFileType(hOut) : FILE_TYPE_UNKNOWN;
  bool out_valid = (outType == FILE_TYPE_DISK || outType == FILE_TYPE_PIPE || outType == FILE_TYPE_CHAR);
  if (!out_valid) {
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
      if (freopen("CONOUT$", "w", stdout) != NULL) {
        setvbuf(stdout, NULL, _IONBF, 0);
      }
      if (freopen("CONOUT$", "w", stderr) != NULL) {
        setvbuf(stderr, NULL, _IONBF, 0);
      }
    }
  }
}

int main(int argc, char **argv) {
  if (argc > 1) {
    cf_attach_parent_console_if_needed();
  }
  const char *swf_path = NULL;
  const char *capture_path = NULL;
  const char *shader_path = NULL;
  const char *backend_pref = "auto";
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
    } else if (strcmp(argv[i], "--backend") == 0 && i + 1 < argc) {
      backend_pref = argv[++i];
    } else if (strcmp(argv[i], "--base-dir") == 0 && i + 1 < argc) {
      base_dir = argv[++i];
    } else if (strcmp(argv[i], "--url") == 0 && i + 1 < argc) {
      g_override_swf_url = argv[++i];
    } else if (strcmp(argv[i], "--flashvars") == 0 && i + 1 < argc) {
      g_override_flashvars = argv[++i];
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
    if (!cf_gpu_init(GetModuleHandleA(NULL), NULL, width, height, shader_path, backend_pref)) { cf_io_shutdown(); return 1; }
    bool loaded = swf_path ? session_load_file(&sess, swf_path, base_dir != NULL)
                           : session_load_demo(&sess, demo_id);
    if (!loaded) { cf_gpu_shutdown(); cf_io_shutdown(); return 1; }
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
        cf_gpu_shutdown();
        cf_io_shutdown();
        return 1;
      }
      last_audio_len = alen;
      total_audio_bytes += alen;
      total_io_out_bytes += iolen;
      if (f == 0) { first_cpu = cm; first_gpu = gm; }
      else { cpu_sum += cm; gpu_sum += gm; }
    }

    if (capture_path && !cf_gpu_save_bmp(capture_path)) {
      fprintf(stderr, "CleverFlash: failed to save BMP '%s'\n", capture_path);
      session_free(&sess);
      cf_gpu_shutdown();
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

    printf("=== CleverFlash v%u.%u.%u Headless GPU Capture (%s) ===\n",
           (cfVersion() >> 16) & 0xFFu, (cfVersion() >> 8) & 0xFFu, cfVersion() & 0xFFu,
           cf_gpu_backend_label());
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
    cf_gpu_shutdown();
    cf_io_shutdown();
    return jit_ok ? 0 : 1;
  }

  /* Interactive Win32 Desktop GUI (Toolbar + URL/File Picker + D3D11 Viewport + Telemetry HUD + Console) */
  HINSTANCE hInst = GetModuleHandleA(NULL);
  memset(&g_win, 0, sizeof(g_win));
  g_win.running = true;
  g_win.switch_demo = -1;
  g_win.preview_flags = preview_flags;
  g_win.ui_font = CreateFontA(-13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                              OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                              DEFAULT_PITCH | FF_SWISS, "Segoe UI");
  g_win.mono_font = CreateFontA(-12, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                FIXED_PITCH | FF_MODERN, "Consolas");
  g_win.title_font = CreateFontA(-34, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                 DEFAULT_PITCH | FF_SWISS, "Segoe UI");
  g_win.hint_font = CreateFontA(-13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                DEFAULT_PITCH | FF_SWISS, "Segoe UI");
  g_win.br_bar   = CreateSolidBrush(RGB(18, 23, 38));
  g_win.br_hud   = CreateSolidBrush(RGB(13, 18, 32));
  g_win.br_edit  = CreateSolidBrush(RGB(9, 13, 24));
  g_win.br_stage = CreateSolidBrush(RGB(10, 13, 22));

  WNDCLASSEXA wc;
  memset(&wc, 0, sizeof(wc));
  wc.cbSize = sizeof(wc);
  wc.style = CS_HREDRAW | CS_VREDRAW;
  wc.lpfnWndProc = cf_wndproc;
  wc.hInstance = hInst;
  wc.hIcon = (HICON)LoadImageA(hInst, MAKEINTRESOURCEA(IDI_CF_APP_ICON), IMAGE_ICON,
                               GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR);
  wc.hIconSm = (HICON)LoadImageA(hInst, MAKEINTRESOURCEA(IDI_CF_APP_ICON), IMAGE_ICON,
                                 GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
  wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
  wc.hbrBackground = g_win.br_bar;
  wc.lpszClassName = "CleverFlashWindow";
  RegisterClassExA(&wc);

  WNDCLASSEXA vp_wc;
  memset(&vp_wc, 0, sizeof(vp_wc));
  vp_wc.cbSize = sizeof(vp_wc);
  vp_wc.style = CS_HREDRAW | CS_VREDRAW | CS_OWNDC;
  vp_wc.lpfnWndProc = cf_vp_wndproc;
  vp_wc.hInstance = hInst;
  vp_wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
  vp_wc.lpszClassName = "CleverFlashViewport";
  RegisterClassExA(&vp_wc);

  WNDCLASSEXA wl_wc;
  memset(&wl_wc, 0, sizeof(wl_wc));
  wl_wc.cbSize = sizeof(wl_wc);
  wl_wc.style = CS_HREDRAW | CS_VREDRAW;
  wl_wc.lpfnWndProc = cf_welcome_wndproc;
  wl_wc.hInstance = hInst;
  wl_wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
  wl_wc.hbrBackground = g_win.br_stage;
  wl_wc.lpszClassName = "CleverFlashWelcome";
  RegisterClassExA(&wl_wc);

  RECT rc = { 0, 0, (LONG)width, (LONG)(height + CF_TOOLBAR_H + CF_HUD_H) };
  AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
  HWND hwnd = CreateWindowExA(0, wc.lpszClassName, "CleverFlash v1.0 - Native Desktop Flash Player (D3D11 + Raw TCP)",
                              WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                              CW_USEDEFAULT, CW_USEDEFAULT,
                              rc.right - rc.left, rc.bottom - rc.top,
                              NULL, NULL, hInst, NULL);
  if (!hwnd) { cf_io_shutdown(); return 1; }
  g_win.main_hwnd = hwnd;

  /* Enable Windows 10/11 dark title bar when available (no extra link lib required) */
  HMODULE hDwm = LoadLibraryA("dwmapi.dll");
  if (hDwm) {
    typedef HRESULT (WINAPI *DwmSetAttrFn)(HWND, DWORD, LPCVOID, DWORD);
    DwmSetAttrFn fn = NULL;
    FARPROC p = GetProcAddress(hDwm, "DwmSetWindowAttribute");
    memcpy(&fn, &p, sizeof(fn));
    if (fn) {
      BOOL dark = TRUE;
      fn(hwnd, 20u, &dark, (DWORD)sizeof(dark));
    }
    FreeLibrary(hDwm);
  }
  DragAcceptFiles(hwnd, TRUE);

  /* Top toolbar controls */
  g_win.url_hwnd = CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", swf_path ? swf_path : "",
                                   WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                                   0, 0, 300, 26, hwnd, (HMENU)(INT_PTR)ID_EDIT_URL, hInst, NULL);
  SendMessageA(g_win.url_hwnd, WM_SETFONT, (WPARAM)g_win.ui_font, TRUE);
  SendMessageA(g_win.url_hwnd, 0x1501u /* EM_SETCUEBANNER */, FALSE,
               (LPARAM)L"Enter SWF URL (https://...) or local .swf path - press Enter to load");
  g_win.orig_url_proc = (WNDPROC)SetWindowLongPtrA(g_win.url_hwnd, GWLP_WNDPROC, (LONG_PTR)cf_url_edit_proc);

  g_win.btn_load_hwnd    = CreateWindowA("BUTTON", "Load",       WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 50, 26, hwnd, (HMENU)(INT_PTR)ID_BTN_LOAD, hInst, NULL);
  g_win.btn_open_hwnd    = CreateWindowA("BUTTON", "Open .SWF",  WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 76, 26, hwnd, (HMENU)(INT_PTR)ID_BTN_OPEN, hInst, NULL);
  g_win.combo_demo_hwnd  = CreateWindowA("COMBOBOX", "",         WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL, 0, 0, 96, 180, hwnd, (HMENU)(INT_PTR)ID_COMBO_DEMO, hInst, NULL);
  g_win.btn_play_hwnd    = CreateWindowA("BUTTON", "Play/Pause", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 70, 26, hwnd, (HMENU)(INT_PTR)ID_BTN_PLAY, hInst, NULL);
  g_win.btn_step_hwnd    = CreateWindowA("BUTTON", "Step",       WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 46, 26, hwnd, (HMENU)(INT_PTR)ID_BTN_STEP, hInst, NULL);
  g_win.btn_reset_hwnd   = CreateWindowA("BUTTON", "Reset",      WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 48, 26, hwnd, (HMENU)(INT_PTR)ID_BTN_RESET, hInst, NULL);
  g_win.btn_mute_hwnd    = CreateWindowA("BUTTON", "Audio: On",  WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 74, 26, hwnd, (HMENU)(INT_PTR)ID_BTN_MUTE, hInst, NULL);
  g_win.btn_console_hwnd = CreateWindowA("BUTTON", "Console",    WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 62, 26, hwnd, (HMENU)(INT_PTR)ID_BTN_CONSOLE, hInst, NULL);
  g_win.btn_clear_log_hwnd = CreateWindowA("BUTTON", "Clear",    WS_CHILD | BS_PUSHBUTTON, 0, 0, 48, 24, hwnd, (HMENU)(INT_PTR)ID_BTN_CLEAR_LOG, hInst, NULL);

  SendMessageA(g_win.combo_demo_hwnd, CB_ADDSTRING, 0, (LPARAM)"Demos...");
  SendMessageA(g_win.combo_demo_hwnd, CB_ADDSTRING, 0, (LPARAM)"0: Showcase");
  SendMessageA(g_win.combo_demo_hwnd, CB_ADDSTRING, 0, (LPARAM)"1: Curves");
  SendMessageA(g_win.combo_demo_hwnd, CB_ADDSTRING, 0, (LPARAM)"2: AVM1");
  SendMessageA(g_win.combo_demo_hwnd, CB_ADDSTRING, 0, (LPARAM)"3: AVM2");
  SendMessageA(g_win.combo_demo_hwnd, CB_ADDSTRING, 0, (LPARAM)"4: Stage3D");
  SendMessageA(g_win.combo_demo_hwnd, CB_ADDSTRING, 0, (LPARAM)"5: Phase 6");
  SendMessageA(g_win.combo_demo_hwnd, CB_SETCURSEL, (WPARAM)(demo_explicit ? (int)(demo_id + 1u) : 0), 0);

  HWND ui_ctls[] = {
    g_win.btn_load_hwnd, g_win.btn_open_hwnd, g_win.combo_demo_hwnd,
    g_win.btn_play_hwnd, g_win.btn_step_hwnd, g_win.btn_reset_hwnd,
    g_win.btn_mute_hwnd, g_win.btn_console_hwnd, g_win.btn_clear_log_hwnd
  };
  for (size_t ci = 0u; ci < sizeof(ui_ctls) / sizeof(ui_ctls[0]); ci++) {
    if (ui_ctls[ci]) SendMessageA(ui_ctls[ci], WM_SETFONT, (WPARAM)g_win.ui_font, TRUE);
  }

  /* Dedicated child viewport HWND for D3D11 SwapChain + empty-state welcome overlay */
  g_win.vp_hwnd = CreateWindowExA(0, vp_wc.lpszClassName, "",
                                  WS_CHILD | WS_TABSTOP,
                                  0, CF_TOOLBAR_H, (int)width, (int)height,
                                  hwnd, NULL, hInst, NULL);
  g_win.welcome_hwnd = CreateWindowExA(0, wl_wc.lpszClassName, "",
                                       WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                                       0, CF_TOOLBAR_H, (int)width, (int)height,
                                       hwnd, NULL, hInst, NULL);
  g_win.vp_w = width;
  g_win.vp_h = height;

  /* Bottom 2-line Telemetry HUD + collapsible Trace Console */
  g_win.hud1_hwnd = CreateWindowA("STATIC", "CleverFlash | Ready - no SWF loaded",
                                  WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP | SS_ENDELLIPSIS,
                                  8, (int)height + CF_TOOLBAR_H + 4, (int)width - 16, 17,
                                  hwnd, (HMENU)(INT_PTR)ID_LBL_STATUS1, hInst, NULL);
  g_win.hud2_hwnd = CreateWindowA("STATIC", "Open a .swf file, enter a URL, drag & drop, or choose a demo.",
                                  WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP | SS_ENDELLIPSIS,
                                  8, (int)height + CF_TOOLBAR_H + 23, (int)width - 16, 17,
                                  hwnd, (HMENU)(INT_PTR)ID_LBL_STATUS2, hInst, NULL);
  g_win.console_hwnd = CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", "(no trace output yet)",
                                       WS_CHILD | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY,
                                       0, 0, (int)width, CF_CONSOLE_H,
                                       hwnd, (HMENU)(INT_PTR)ID_EDIT_CONSOLE, hInst, NULL);
  SendMessageA(g_win.hud1_hwnd, WM_SETFONT, (WPARAM)g_win.mono_font, TRUE);
  SendMessageA(g_win.hud2_hwnd, WM_SETFONT, (WPARAM)g_win.mono_font, TRUE);
  SendMessageA(g_win.console_hwnd, WM_SETFONT, (WPARAM)g_win.mono_font, TRUE);

  gui_layout();

  if (!cf_gpu_init(hInst, g_win.vp_hwnd, g_win.vp_w, g_win.vp_h, shader_path, backend_pref)) { cf_io_shutdown(); return 1; }
  cf_audio_init();

  if (swf_path) {
    if (session_load_file(&sess, swf_path, base_dir != NULL)) {
      gui_set_movie_loaded(true);
    } else {
      gui_set_movie_loaded(false);
      snprintf(g_win.status_override, sizeof(g_win.status_override),
               "Load failed: %s", swf_path);
      gui_append_console_line("[CF:ERR:IO] ", g_win.status_override, (uint32_t)strlen(g_win.status_override));
    }
  } else if (demo_explicit) {
    if (session_load_demo(&sess, demo_id)) {
      gui_set_movie_loaded(true);
    }
  } else {
    gui_set_movie_loaded(false);
  }

  ShowWindow(hwnd, SW_SHOW);
  UpdateWindow(hwnd);
  SetFocus(g_win.has_movie ? g_win.vp_hwnd : g_win.welcome_hwnd);

  double last_ms = cf_now_ms();
  double hud_ms = last_ms - 500.0;
  uint32_t fps_frames = 0;
  double cpu_acc = 0.0, gpu_acc = 0.0;
  uint32_t perf_n = 0u;

  while (g_win.running) {
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
      if (msg.message == WM_QUIT) g_win.running = false;
      TranslateMessage(&msg);
      DispatchMessageA(&msg);
    }
    if (!g_win.running) break;

    if (g_win.has_pending_load) {
      g_win.has_pending_load = false;
      g_override_swf_url = NULL;
      g_override_flashvars = NULL;
      g_win.status_override[0] = '\0';
      gui_clear_console();
      SetWindowTextA(g_win.hud1_hwnd, "Loading SWF...");
      UpdateWindow(g_win.hud1_hwnd);
      if (session_load_file(&sess, g_win.pending_load_path, false)) {
        gui_set_movie_loaded(true);
        SendMessageA(g_win.combo_demo_hwnd, CB_SETCURSEL, (WPARAM)0, 0);
        SetWindowTextA(g_win.url_hwnd, g_win.pending_load_path);
      } else {
        snprintf(g_win.status_override, sizeof(g_win.status_override),
                 "Failed to load: %s", g_win.pending_load_path);
        gui_append_console_line("[CF:ERR:IO] ", g_win.status_override, (uint32_t)strlen(g_win.status_override));
      }
      SetFocus(g_win.has_movie ? g_win.vp_hwnd : g_win.welcome_hwnd);
    }
    if (g_win.switch_demo >= 0) {
      g_win.status_override[0] = '\0';
      gui_clear_console();
      if (session_load_demo(&sess, (uint32_t)g_win.switch_demo)) {
        gui_set_movie_loaded(true);
      }
      SendMessageA(g_win.combo_demo_hwnd, CB_SETCURSEL, (WPARAM)(g_win.switch_demo + 1), 0);
      SetWindowTextA(g_win.url_hwnd, "");
      g_win.switch_demo = -1;
      if (g_win.has_movie && g_win.vp_hwnd) SetFocus(g_win.vp_hwnd);
    }
    if (g_win.run_jit && g_win.has_movie) {
      g_win.run_jit = false;
      run_jit_bench(&sess);
    }

    double now = cf_now_ms();
    if (!g_win.has_movie) {
      g_win.pending_ctrl = 0;
      g_win.run_jit = false;
      gui_sync_console_widget();
      if (now - hud_ms >= 500.0) {
        double ws_mb = 0.0, priv_mb = 0.0;
        cf_query_memory_mb(&ws_mb, &priv_mb);
        uint32_t ver = cfVersion();
        char line1[420], line2[420], title[256];
        if (g_win.status_override[0]) {
          snprintf(line1, sizeof(line1), "%s", g_win.status_override);
        } else {
          snprintf(line1, sizeof(line1), "CleverFlash v%u.%u.%u (%s) | Ready - no SWF loaded",
                   (ver >> 16) & 0xFFu, (ver >> 8) & 0xFFu, ver & 0xFFu, cf_gpu_backend_label());
        }
        snprintf(line2, sizeof(line2),
                 "RAM %.1fM (P %.1fM) | Enter a SWF URL, open/drop a .swf file, or choose a demo",
                 ws_mb, priv_mb);
        SetWindowTextA(g_win.hud1_hwnd, line1);
        SetWindowTextA(g_win.hud2_hwnd, line2);
        snprintf(title, sizeof(title), "Clever Flash Emulator v%u.%u.%u (%s)",
                 (ver >> 16) & 0xFFu, (ver >> 8) & 0xFFu, ver & 0xFFu, cf_gpu_backend_label());
        SetWindowTextA(hwnd, title);
        hud_ms = now;
      }
      last_ms = now;
      Sleep(16);
      continue;
    }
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

    /* Map viewport coordinates -> exact letterboxed stage coordinates (matching cf_d3d11.c) */
    CfTelemetry tel;
    memset(&tel, 0, sizeof(tel));
    static float last_sw = 800.0f, last_sh = 500.0f;
    float cur_min_x = g_win.has_stage_rect ? g_win.stage_min_x : 0.0f;
    float cur_min_y = g_win.has_stage_rect ? g_win.stage_min_y : 0.0f;
    float cur_sw    = g_win.has_stage_rect ? g_win.stage_w : last_sw;
    float cur_sh    = g_win.has_stage_rect ? g_win.stage_h : last_sh;
    float vp_fw = (float)g_win.vp_w;
    float vp_fh = (float)g_win.vp_h;
    if (g_win.vp_hwnd) {
      RECT vr;
      if (GetClientRect(g_win.vp_hwnd, &vr)) {
        int vw = vr.right - vr.left;
        int vh = vr.bottom - vr.top;
        if (vw > 0 && vh > 0) { vp_fw = (float)vw; vp_fh = (float)vh; }
      }
    }
    float ev_mx = g_win.mouse_x;
    float ev_my = g_win.mouse_y;
    uint8_t ev_btns = g_win.mouse_btns;
    mouse_q_pop(&ev_mx, &ev_my, &ev_btns);

    float sx = vp_fw / cur_sw;
    float sy = vp_fh / cur_sh;
    float sc = (sx < sy) ? sx : sy;
    float ox = (vp_fw - cur_sw * sc) * 0.5f;
    float oy = (vp_fh - cur_sh * sc) * 0.5f;
    float inv_sc = (sc > 0.001f) ? (1.0f / sc) : 1.0f;
    float st_mx = cur_min_x + (ev_mx - ox) * inv_sc;
    float st_my = cur_min_y + (ev_my - oy) * inv_sc;

    uint16_t step_key = 0u, step_char = 0u;
    uint8_t step_is_up = 0u;
    if (!key_q_pop(&step_key, &step_char, &step_is_up)) {
      step_key = g_win.pending_vk;
      g_win.pending_vk = 0u;
    } else if (step_is_up) {
      ctrl |= 0x10u;
    }

    double cm = 0.0, gm = 0.0;
    uint32_t alen = 0u, iolen = 0u;
    uint32_t live_keys = g_win.keys_mask | poll_async_keys_mask(g_win.vp_hwnd);
    session_step(&sess, dt, st_mx, st_my, ev_btns, ctrl, live_keys,
                 step_key, step_char, g_win.preview_flags,
                 true, true, !g_win.muted, &tel, &alen, &iolen, &cm, &gm);
    if (tel.stage_w > 1.0f) last_sw = tel.stage_w;
    if (tel.stage_h > 1.0f) last_sh = tel.stage_h;
    cpu_acc += cm;
    gpu_acc += gm;
    perf_n++;
    gui_sync_console_widget();

    fps_frames++;
    if (now - hud_ms >= 250.0) {
      double fps = (double)fps_frames * 1000.0 / (now - hud_ms);
      double avg_cm = perf_n > 0u ? (cpu_acc / (double)perf_n) : 0.0;
      double avg_gm = perf_n > 0u ? (gpu_acc / (double)perf_n) : 0.0;
      double ws_mb = 0.0, priv_mb = 0.0;
      cf_query_memory_mb(&ws_mb, &priv_mb);
      CfIoStats iost;
      cf_io_get_stats(&iost);
      uint32_t total_io = iost.http_reqs + iost.file_reqs + iost.sock_events + iost.lso_loads + iost.lso_saves;

      uint32_t ver = cfVersion();
      char line1[420];
      if (g_win.status_override[0]) {
        snprintf(line1, sizeof(line1), "%s | %.0f FPS", g_win.status_override, fps);
      } else {
        snprintf(line1, sizeof(line1),
                 "CleverFlash v%u.%u.%u (%s) | %s | SWF v%u %s | Frame %u/%u | %.0f FPS | CPU %.1f ms | GPU %.1f ms",
                 (ver >> 16) & 0xFFu, (ver >> 8) & 0xFFu, ver & 0xFFu, cf_gpu_backend_label(),
                 sess.label, tel.swf_version, tel.is_avm2 ? "AVM2" : "AVM1",
                 tel.cur_frame + 1u, tel.total_frames, fps, avg_cm, avg_gm);
      }
      char line2[420];
      snprintf(line2, sizeof(line2),
               "RAM %.1fM (P %.1fM) | LRU %.0fK | Draws %u | Tris %u | Curves %u | Filt %u | S3D %u | Child %u | IO %u(%u) | Sock %u | Aud %u | %s (%u ops)",
               ws_mb, priv_mb, (double)tel.lru_used_bytes / 1024.0,
               tel.draw_calls, tel.visible_tris, tel.visible_curves,
               tel.filter_pass_count, tel.stage3d_draw_calls, tel.child_swf_count,
               tel.pending_io_count, total_io, iost.active_sockets,
               tel.audio_active_channels, vm_mode_label(tel.vm_mode), tel.vm_ops_executed);
      SetWindowTextA(g_win.hud1_hwnd, line1);
      SetWindowTextA(g_win.hud2_hwnd, line2);

      char title[256];
      snprintf(title, sizeof(title), "CleverFlash v%u.%u.%u (%s) - %s (%.0f FPS)",
               (ver >> 16) & 0xFFu, (ver >> 8) & 0xFFu, ver & 0xFFu, cf_gpu_backend_label(), sess.label, fps);
      SetWindowTextA(hwnd, title);

      hud_ms = now;
      fps_frames = 0;
      cpu_acc = 0.0;
      gpu_acc = 0.0;
      perf_n = 0u;
    }
  }

  session_free(&sess);
  cf_audio_shutdown();
  cf_gpu_shutdown();
  cf_io_shutdown();
  DestroyWindow(hwnd);
  if (g_win.ui_font) DeleteObject(g_win.ui_font);
  if (g_win.mono_font) DeleteObject(g_win.mono_font);
  if (g_win.title_font) DeleteObject(g_win.title_font);
  if (g_win.hint_font) DeleteObject(g_win.hint_font);
  if (g_win.br_bar) DeleteObject(g_win.br_bar);
  if (g_win.br_hud) DeleteObject(g_win.br_hud);
  if (g_win.br_edit) DeleteObject(g_win.br_edit);
  if (g_win.br_stage) DeleteObject(g_win.br_stage);
  return 0;
}
