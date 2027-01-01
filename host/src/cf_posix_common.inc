/*
 * CleverFlash v1.0.0 — Shared POSIX Session, Input Queue, CLI & Stepping Core
 * Included by `host/src/cf_main_linux.c` and `host/src/cf_main_macos.m`.
 */

#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "cf_host.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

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

static uint32_t cf_f32_bits(float v) { uint32_t u = 0u; memcpy(&u, &v, sizeof(u)); return u; }
static uint32_t cf_rd_u32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static float cf_rd_f32(const uint8_t *p) { uint32_t u = cf_rd_u32(p); float f = 0.0f; memcpy(&f, &u, sizeof(f)); return f; }

#define CF_KEY_Q_CAP   32u
#define CF_MOUSE_Q_CAP 32u

typedef struct { uint16_t key_code, char_code; uint8_t is_up; } CfKeyEv;
typedef struct { float x, y; uint8_t btns; } CfMouseEv;

typedef struct {
  uint32_t handle;
  char     label[256];
} CfPosixSession;

typedef struct {
  bool      has_movie;
  bool      running;
  bool      muted;
  uint8_t   preview_flags;
  uint8_t   pending_ctrl;
  uint32_t  win_w, win_h;
  float     mouse_x, mouse_y;
  uint8_t   mouse_btns;
  uint32_t  keys_mask;
  CfKeyEv   key_q[CF_KEY_Q_CAP];
  uint32_t  key_q_h, key_q_t;
  CfMouseEv mouse_q[CF_MOUSE_Q_CAP];
  uint32_t  mouse_q_h, mouse_q_t;
  bool      has_stage_rect;
  float     stage_min_x, stage_min_y, stage_w, stage_h;
  CfPosixSession sess;
} CfPosixApp;

static CfPosixApp g_app;

static void cf_key_push(uint16_t kc, uint16_t ch, uint8_t is_up) {
  uint32_t nxt = (g_app.key_q_t + 1u) % CF_KEY_Q_CAP;
  if (nxt == g_app.key_q_h) g_app.key_q_h = (g_app.key_q_h + 1u) % CF_KEY_Q_CAP;
  g_app.key_q[g_app.key_q_t].key_code = kc;
  g_app.key_q[g_app.key_q_t].char_code = ch;
  g_app.key_q[g_app.key_q_t].is_up = is_up;
  g_app.key_q_t = nxt;
}

static bool cf_key_pop(uint16_t *kc, uint16_t *ch, uint8_t *is_up) {
  if (g_app.key_q_h == g_app.key_q_t) return false;
  *kc = g_app.key_q[g_app.key_q_h].key_code;
  *ch = g_app.key_q[g_app.key_q_h].char_code;
  *is_up = g_app.key_q[g_app.key_q_h].is_up;
  g_app.key_q_h = (g_app.key_q_h + 1u) % CF_KEY_Q_CAP;
  return true;
}

static void cf_mouse_push(float x, float y, uint8_t btns) {
  uint32_t nxt = (g_app.mouse_q_t + 1u) % CF_MOUSE_Q_CAP;
  if (nxt == g_app.mouse_q_h) g_app.mouse_q_h = (g_app.mouse_q_h + 1u) % CF_MOUSE_Q_CAP;
  g_app.mouse_q[g_app.mouse_q_t].x = x;
  g_app.mouse_q[g_app.mouse_q_t].y = y;
  g_app.mouse_q[g_app.mouse_q_t].btns = btns;
  g_app.mouse_q_t = nxt;
}

static bool cf_mouse_pop(float *x, float *y, uint8_t *btns) {
  if (g_app.mouse_q_h == g_app.mouse_q_t) return false;
  *x = g_app.mouse_q[g_app.mouse_q_h].x;
  *y = g_app.mouse_q[g_app.mouse_q_h].y;
  *btns = g_app.mouse_q[g_app.mouse_q_h].btns;
  g_app.mouse_q_h = (g_app.mouse_q_h + 1u) % CF_MOUSE_Q_CAP;
  return true;
}

static void cf_posix_session_free(CfPosixSession *s) {
  if (s->handle != 0u) { cfSessionDestroy(s->handle); s->handle = 0u; }
}

static void cf_posix_gpu_clear_resources(void) {
#ifdef CF_HAVE_WGPU
  cf_wgpu_clear_resources();
#else
  cf_gl_clear_resources();
#endif
}

static bool cf_posix_gpu_execute_cmdbuf(const uint8_t *cmd, size_t cmd_len, bool present) {
#ifdef CF_HAVE_WGPU
  return cf_wgpu_execute_cmdbuf(cmd, cmd_len, present);
#else
  return cf_gl_execute_cmdbuf(cmd, cmd_len, present);
#endif
}

static bool cf_posix_gpu_resize(uint32_t w, uint32_t h) {
#ifdef CF_HAVE_WGPU
  return cf_wgpu_resize(w, h);
#else
  return cf_gl_resize(w, h);
#endif
}

static bool cf_posix_gpu_save_bmp(const char *path) {
#ifdef CF_HAVE_WGPU
  return cf_wgpu_save_bmp(path);
#else
  return cf_gl_save_bmp(path);
#endif
}

static const char *cf_posix_gpu_label(void) {
#ifdef CF_HAVE_WGPU
  return cf_wgpu_backend_label();
#else
  return "OpenGL 3.3";
#endif
}

static void cf_posix_gpu_shutdown(void) {
#ifdef CF_HAVE_WGPU
  cf_wgpu_shutdown();
#else
  cf_gl_shutdown();
#endif
}

static bool cf_posix_load_bytes(CfPosixSession *s, const uint8_t *raw, size_t len, const char *label) {
  cf_posix_session_free(s);
  g_app.mouse_q_h = g_app.mouse_q_t = 0u;
  g_app.key_q_h = g_app.key_q_t = 0u;
  g_app.has_stage_rect = false;
  cf_posix_gpu_clear_resources();
  cf_audio_reset();
  cf_io_reset_sockets();
  uint32_t sid = cfSessionCreate(raw, (uint64_t)len);
  if (sid == 0u) {
    uint8_t *err = cfSessionLastError();
    if (err) {
      fprintf(stderr, "CleverFlash load error (%s): %.*s\n", label, (int)clv_bytes_len(err), (const char *)clv_bytes_data(err));
      clv_drop(err);
    }
    return false;
  }
  s->handle = sid;
  snprintf(s->label, sizeof(s->label), "%s", label);
  g_app.has_movie = true;
  return true;
}

static bool cf_posix_load_demo(CfPosixSession *s, uint32_t id) {
  uint8_t *swf = cfGenerateDemoSwf(id);
  if (!swf) return false;
  char lbl[64];
  snprintf(lbl, sizeof(lbl), "Showcase #%u", id);
  bool ok = cf_posix_load_bytes(s, clv_bytes_data(swf), (size_t)clv_bytes_len(swf), lbl);
  clv_drop(swf);
  return ok;
}

static bool cf_posix_is_http(const char *s) {
  return s && (strncasecmp(s, "http://", 7) == 0 || strncasecmp(s, "https://", 8) == 0);
}

static bool cf_posix_load_source(CfPosixSession *s, const char *path, bool has_base_dir, const char *flashvars) {
  uint8_t *raw = NULL;
  size_t nr = 0u;
  if (cf_posix_is_http(path)) {
    uint16_t sc = 0u;
    if (!cf_io_fetch_url(path, &raw, &nr, &sc) || !raw || nr == 0u) {
      fprintf(stderr, "CleverFlash: failed to download '%s' (HTTP %u)\n", path, (unsigned)sc);
      free(raw);
      return false;
    }
    if (!has_base_dir) {
      const char *q = strchr(path, '?');
      size_t plen = q ? (size_t)(q - path) : strlen(path);
      const char *sl = NULL;
      for (size_t i = 0u; i < plen; i++) if (path[i] == '/') sl = path + i;
      if (sl) {
        char base[1024];
        size_t blen = (size_t)(sl - path + 1);
        if (blen >= sizeof(base)) blen = sizeof(base) - 1u;
        memcpy(base, path, blen); base[blen] = '\0';
        cf_io_set_base_dir(base);
      }
    }
  } else {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "CleverFlash: cannot open '%s'\n", path); return false; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return false; }
    raw = (uint8_t *)malloc((size_t)sz);
    if (!raw) { fclose(f); return false; }
    nr = fread(raw, 1u, (size_t)sz, f);
    fclose(f);
    if (!has_base_dir) {
      const char *sl = strrchr(path, '/');
      if (sl) {
        char dir[1024];
        size_t dlen = (size_t)(sl - path);
        if (dlen == 0u) dlen = 1u;
        if (dlen >= sizeof(dir)) dlen = sizeof(dir) - 1u;
        memcpy(dir, path, dlen); dir[dlen] = '\0';
        cf_io_set_base_dir(dir);
      }
    }
  }
  bool ok = cf_posix_load_bytes(s, raw, nr, path);
  free(raw);
  if (ok) cf_io_queue_host_env_init(cf_posix_is_http(path) ? path : NULL, flashvars);
  return ok;
}

static bool cf_posix_step(
    CfPosixSession *s, float dt_ms, float mx, float my, uint8_t btns, uint8_t ctrl,
    uint32_t keys_mask, uint16_t key_code, uint16_t char_code, uint8_t preview_flags,
    bool exec_gpu, bool present, bool play_audio, CfTelemetry *tel_out) {
  static const uint8_t k_empty = 0u;
  size_t io_in_len = 0u;
  const uint8_t *io_in = cf_io_poll_responses(&io_in_len);
  uint8_t *env = cfSessionStep(
    s->handle, cf_f32_bits(dt_ms), cf_f32_bits(mx), cf_f32_bits(my),
    btns, ctrl, keys_mask, key_code, char_code,
    io_in ? io_in : &k_empty, (uint64_t)io_in_len, preview_flags);
  if (!env) return false;

  const uint8_t *p = clv_bytes_data(env);
  uint64_t n = clv_bytes_len(env);
  if (n < 28u || cf_rd_u32(p) != 0x52464643u) { clv_drop(env); return false; }

  uint32_t sl = cf_rd_u32(p + 4), cl = cf_rd_u32(p + 8), tl = cf_rd_u32(p + 12);
  uint32_t trl = cf_rd_u32(p + 16), al = cf_rd_u32(p + 20), iol = cf_rd_u32(p + 24);
  if (28u + (uint64_t)sl + cl + tl + trl + al + iol > n) { clv_drop(env); return false; }

  const uint8_t *cmd_ptr = p + 28u + sl;
  const uint8_t *tel_ptr = cmd_ptr + cl;
  const uint8_t *tr_ptr  = tel_ptr + tl;
  const uint8_t *aud_ptr = tr_ptr + trl;
  const uint8_t *io_ptr  = aud_ptr + al;

  if (cl >= 24u && cf_rd_u32(cmd_ptr) == 0x52474643u) {
    float sw = cf_rd_f32(cmd_ptr + 16u), sh = cf_rd_f32(cmd_ptr + 20u);
    if (sw >= 1.0f && sh >= 1.0f) {
      g_app.stage_min_x = cf_rd_f32(cmd_ptr + 8u);
      g_app.stage_min_y = cf_rd_f32(cmd_ptr + 12u);
      g_app.stage_w = sw; g_app.stage_h = sh;
      g_app.has_stage_rect = true;
    }
  }
  if (tel_out) cf_decode_telemetry(tel_ptr, tl, tel_out);
  if (trl > 0u) { fwrite(tr_ptr, 1u, trl, stdout); if (tr_ptr[trl - 1u] != '\n') putchar('\n'); fflush(stdout); }
  if (iol > 0u) cf_io_process_requests(io_ptr, iol);
  if (play_audio && al > 0u) cf_audio_submit_pcm(aud_ptr, al);
  bool ok = exec_gpu ? cf_posix_gpu_execute_cmdbuf(cmd_ptr, cl, present) : true;
  clv_drop(env);
  return ok;
}

static void cf_posix_map_mouse(float raw_x, float raw_y, float *out_sx, float *out_sy) {
  float sw = g_app.has_stage_rect ? g_app.stage_w : 800.0f;
  float sh = g_app.has_stage_rect ? g_app.stage_h : 500.0f;
  float mnx = g_app.has_stage_rect ? g_app.stage_min_x : 0.0f;
  float mny = g_app.has_stage_rect ? g_app.stage_min_y : 0.0f;
  float fw = (float)(g_app.win_w ? g_app.win_w : 1u);
  float fh = (float)(g_app.win_h ? g_app.win_h : 1u);
  float sx = fw / sw, sy = fh / sh;
  float sc = (sx < sy) ? sx : sy;
  float ox = (fw - sw * sc) * 0.5f;
  float oy = (fh - sh * sc) * 0.5f;
  float inv = (sc > 0.001f) ? (1.0f / sc) : 1.0f;
  *out_sx = mnx + (raw_x - ox) * inv;
  *out_sy = mny + (raw_y - oy) * inv;
}

typedef struct {
  const char *swf_path;
  const char *capture_path;
  const char *base_dir;
  const char *flashvars;
  int         demo_id;
  uint32_t    frames;
  uint32_t    width, height;
  bool        offline;
  bool        play_mode;
  bool        list_symbols;
  bool        jit_bench;
  uint8_t     preview_flags;
} CfPosixCli;

static void cf_parse_cli(int argc, char **argv, CfPosixCli *c) {
  memset(c, 0, sizeof(*c));
  c->demo_id = -1;
  c->frames = 1u;
  c->width = 960u;
  c->height = 600u;
  c->preview_flags = 0x04u;
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--demo") == 0 && i + 1 < argc) c->demo_id = atoi(argv[++i]);
    else if (strcmp(argv[i], "--swf") == 0 && i + 1 < argc) c->swf_path = argv[++i];
    else if (strcmp(argv[i], "--capture") == 0 && i + 1 < argc) c->capture_path = argv[++i];
    else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) c->frames = (uint32_t)atoi(argv[++i]);
    else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) c->width = (uint32_t)atoi(argv[++i]);
    else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) c->height = (uint32_t)atoi(argv[++i]);
    else if (strcmp(argv[i], "--base-dir") == 0 && i + 1 < argc) c->base_dir = argv[++i];
    else if (strcmp(argv[i], "--flashvars") == 0 && i + 1 < argc) c->flashvars = argv[++i];
    else if (strcmp(argv[i], "--offline") == 0) c->offline = true;
    else if (strcmp(argv[i], "--play") == 0) c->play_mode = true;
    else if (strcmp(argv[i], "--list-symbols") == 0) c->list_symbols = true;
    else if (strcmp(argv[i], "--preview-symbols") == 0) c->preview_flags |= 0x01u;
    else if (strcmp(argv[i], "--fit-stage") == 0) c->preview_flags |= 0x02u;
    else if (strcmp(argv[i], "--no-diag") == 0) c->preview_flags &= (uint8_t)~0x04u;
    else if (strcmp(argv[i], "--trace-verbose") == 0) c->preview_flags |= 0x0Cu;
    else if (strcmp(argv[i], "--jit-bench") == 0) c->jit_bench = true;
    else if (argv[i][0] != '-' && !c->swf_path) c->swf_path = argv[i];
  }
}
