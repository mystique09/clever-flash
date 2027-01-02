/*
 * CleverFlash v0.4.0 — Native Direct3D 11 Zero-DLL GPU Renderer & WinMM Audio
 * (host/src/cf_d3d11.c)
 *
 * Executes the exact `CFGR` v1..3 + `CF3D` v1 binary command streams emitted by pure CleverLang:
 *   - 4x MSAA hardware render target + D24S8 depth/stencil buffer
 *   - Per-sample 4x MSAA Loop-Blinn quadratic Bezier evaluation (`SV_SampleIndex`)
 *   - Formally-verified 8-bit stencil-then-cover + nested `clipDepth` push/pop
 *   - Solid, Linear/Radial/Focal Gradient, and Bitmap fills + Flash CXFORM
 *   - All 14 Flash BlendModes (`CMD_SET_BLEND = 9`)
 *   - Pooled offscreen 4x MSAA GPU Pixel Filters (`CMD_FILTER_BEGIN = 10` / `CMD_FILTER_END = 11`):
 *     Separable 9-tap Gaussian Blur, Glow, DropShadow, Bevel, 4x5 ColorMatrixFilter,
 *     up to 5x5 ConvolutionFilter, DisplacementMapFilter, GradientGlowFilter, and GradientBevelFilter
 *   - Live Stage3D / AGAL HLSL 5.0 execution (`CMD_STAGE3D_STREAM = 12` / `CF3D` v1)
 *     with dynamic `d3dcompiler_47.dll` shader compilation, depth test, culling & blending
 *   - Built-in Windows WIC JPEG decoder & `winmm` 16-buffer stereo PCM audio ring
 *   - O(1) GPU shape & texture residency tables honoring `CMD_EVICT_*` LRU commands
 */

#define COBJMACROS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "cf_host.h"

#include <windows.h>
#include <mmsystem.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wincodec.h>
#include <psapi.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Local COM IIDs (avoids -ldxguid / -luuid dependencies) ---- */

static const GUID kIID_ID3D11Texture2D = {
  0x6f15aaf2u, 0xd208u, 0x4e89u,
  { 0x9au, 0xb4u, 0x48u, 0x95u, 0x35u, 0xd3u, 0x4fu, 0x9cu }
};
static const GUID kIID_IDXGIDevice = {
  0x54ec77fau, 0x1377u, 0x44e6u,
  { 0x8cu, 0x32u, 0x88u, 0xfdu, 0x5fu, 0x44u, 0xc8u, 0x4cu }
};
static const GUID kIID_IDXGIFactory = {
  0x7b7166ecu, 0x21c7u, 0x44aeu,
  { 0xb2u, 0x1au, 0xc9u, 0xaeu, 0x32u, 0x1au, 0xe3u, 0x69u }
};
static const GUID kCLSID_WICImagingFactory = {
  0xcacaf262u, 0x9370u, 0x4615u,
  { 0xa1u, 0x3bu, 0x9fu, 0x55u, 0x39u, 0xdau, 0x4cu, 0x0au }
};
static const GUID kIID_IWICImagingFactory = {
  0xec5ec8a9u, 0xc395u, 0x4314u,
  { 0x9cu, 0x77u, 0x54u, 0xd7u, 0xa9u, 0x35u, 0xffu, 0x70u }
};
static const GUID kGUID_WICPixelFormat32bppRGBA = {
  0xf5c7ad2du, 0x6a8du, 0x43ddu,
  { 0xa7u, 0xa8u, 0xa2u, 0x99u, 0x35u, 0x26u, 0x1au, 0xe9u }
};

#define CF_D3DCOMPILE_STRICT 0x00000800u
#define CF_D3DCOMPILE_OPT3   0x00008000u

#define CF_FILTER_MAX_DEPTH  4u
#define CF_FILTER_MAX_SPECS  8u

#define S3D_MAX_VBS          256u
#define S3D_MAX_IBS          256u
#define S3D_MAX_TEXS         256u
#define S3D_MAX_PROGS        64u
#define S3D_MAX_ATTRS        8u
#define S3D_MAX_SAMPLERS     8u
#define S3D_NO_HANDLE        0xFFFFFFFFu

typedef HRESULT (WINAPI *CfD3DCompileFn)(
  const void *, SIZE_T, const char *, const D3D_SHADER_MACRO *, ID3DInclude *,
  const char *, const char *, UINT, UINT, ID3DBlob **, ID3DBlob **);

#define SAFE_RELEASE(iface, ptr) do { if ((ptr) != NULL) { iface##_Release(ptr); (ptr) = NULL; } } while (0)

/* ---- Constant Buffers Matching host/shaders/flash.hlsl ---- */

typedef struct {
  float mat_row0[4];
  float mat_row1[4];
  float stage_rect[4];
  float inv_fill0[4];
  float inv_fill1[4];
  float cx_mul[4];
  float cx_add[4];
  float solid_color[4];
  float bbox[4];
  float fill_params[4];
  float tex_params[4];
  float grad_colors[16][4];
  float grad_ratios[4][4];
} FlashDrawCB;

_Static_assert(sizeof(FlashDrawCB) == (11u + 16u + 4u) * 16u, "FlashDrawCB alignment");

typedef struct {
  float texel[4];          /* (stepUvX, stepUvY, blurRadius, strength) */
  float color[4];          /* (r, g, b, a) */
  float offset[4];         /* (shiftUvX, shiftUvY, flagsMask, kind) */
  float cm_row0[4];
  float cm_row1[4];
  float cm_row2[4];
  float cm_row3[4];
  float cm_off[4];
  float extra0[4];         /* Conv/Disp/Grad params0 */
  float extra1[4];         /* Disp params1 */
  float extra2[4];         /* Disp params2 */
  float extra3[4];         /* Disp params3 */
  float conv_w[7][4];      /* Up to 25 convolution weights */
  float fgrad_colors[8][4];/* Up to 8 gradient stop RGBA colors */
  float fgrad_ratios[2][4];/* Up to 8 gradient stop ratios */
  float rect_uv[4];        /* (u0, v0, u1, v1) scissored quad bounds in 0..1 RT UV space */
  float uv_bounds[4];      /* (minU, minV, maxU, maxV) valid texel bounds; outside -> 0 */
} FlashFilterCB;

_Static_assert(sizeof(FlashFilterCB) == 31u * 16u, "FlashFilterCB alignment");

/* ---- GPU Cached 2D Shape & Texture Structures ---- */

typedef struct {
  uint8_t       fill_kind;
  uint8_t       spread_mode;
  uint8_t       bitmap_clipped;
  uint8_t       stop_count;
  uint16_t      bitmap_id;
  float         solid[4];
  float         focal_point;
  float         inv_mat[6];
  float         bbox[4];
  float         grad_colors[16][4];
  float         grad_ratios[16];
  uint32_t      tri_count;
  uint32_t      vb_cap;
  bool          vb_dynamic;
  ID3D11Buffer *vb;
} GpuFillBatch;

typedef struct {
  float         color[4];
  uint32_t      tri_count;
  uint32_t      vb_cap;
  bool          vb_dynamic;
  ID3D11Buffer *vb;
} GpuStrokeBatch;

typedef struct {
  uint16_t        fill_count;
  uint16_t        fill_cap;
  GpuFillBatch   *fills;
  uint16_t        stroke_count;
  uint16_t        stroke_cap;
  GpuStrokeBatch *strokes;
} GpuShapeLayer;

typedef struct {
  uint16_t       char_id;
  uint8_t        flags;
  bool           has_bbox;
  uint16_t       layer_count;
  uint16_t       layer_cap;
  float          bbox[4]; /* union of all fills & strokes in shape-local px */
  GpuShapeLayer *layers;
} GpuShape;

typedef struct {
  uint16_t                  tex_id;
  uint32_t                  width;
  uint32_t                  height;
  ID3D11Texture2D          *tex;
  ID3D11ShaderResourceView *srv;
} GpuTexture;

/* ---- Stage3D GPU Resource Structures ---- */

typedef struct {
  uint8_t  active;
  uint8_t  format;
  uint16_t pad;
  uint32_t vb_handle;
  uint32_t buffer_offset;
} S3dAttrBinding;

typedef struct {
  ID3D11Buffer *buf;
  uint32_t      cap_bytes;
  uint32_t      num_verts;
  uint32_t      data32_per_vert;
} S3dGpuVB;

typedef struct {
  ID3D11Buffer *buf;
  uint32_t      cap_bytes;
  uint32_t      num_indices;
} S3dGpuIB;

typedef struct {
  ID3D11Texture2D          *tex;
  ID3D11ShaderResourceView *srv;
  uint32_t                  width;
  uint32_t                  height;
} S3dGpuTex;

typedef struct {
  ID3D11VertexShader *vs;
  ID3D11PixelShader  *ps;
  ID3DBlob           *vs_blob;
  ID3D11InputLayout  *cached_il;
  S3dAttrBinding      cached_attrs[S3D_MAX_ATTRS];
  bool                has_cached_il;
} S3dGpuProg;

/* ---- Renderer Global State ---- */

typedef struct {
  ID3D11Device             *device;
  ID3D11DeviceContext      *ctx;
  IDXGISwapChain           *swapchain;
  HWND                      hwnd;
  uint32_t                  width;
  uint32_t                  height;
  uint32_t                  msaa_samples;

  ID3D11Texture2D          *msaa_rt;
  ID3D11RenderTargetView   *msaa_rtv;
  ID3D11Texture2D          *msaa_ds;
  ID3D11DepthStencilView   *msaa_dsv;
  ID3D11Texture2D          *resolve_tex; /* headless capture resolve target */

  /* 2D Loop-Blinn shaders */
  ID3D11VertexShader       *vs_stencil;
  ID3D11PixelShader        *ps_stencil;
  ID3D11VertexShader       *vs_cover;
  ID3D11PixelShader        *ps_cover;
  ID3D11VertexShader       *vs_stroke;
  ID3D11PixelShader        *ps_stroke;
  ID3D11VertexShader       *vs_full;
  ID3D11PixelShader        *ps_noop;

  /* GPU Filter post-process shaders */
  ID3D11VertexShader       *vs_filt_full;
  ID3D11VertexShader       *vs_filt_rect;
  ID3D11PixelShader        *ps_filt_clear;
  ID3D11PixelShader        *ps_filt_resolve_ms;
  ID3D11PixelShader        *ps_filt_resolve_1x;
  ID3D11PixelShader        *ps_filt_blur;
  ID3D11PixelShader        *ps_filt_glow;
  ID3D11PixelShader        *ps_filt_cmat;
  ID3D11PixelShader        *ps_filt_conv;
  ID3D11PixelShader        *ps_filt_disp;
  ID3D11PixelShader        *ps_filt_grad;
  ID3D11PixelShader        *ps_filt_comp;

  ID3D11InputLayout        *il_stencil;
  ID3D11InputLayout        *il_stroke;
  ID3D11Buffer             *draw_cb;
  ID3D11Buffer             *filter_cb;

  ID3D11RasterizerState    *rs_nocull;
  ID3D11RasterizerState    *rs_nocull_scissor;
  ID3D11BlendState         *bs_none;
  ID3D11BlendState         *bs_opaque;
  ID3D11BlendState         *bs_blend[15]; /* Flash BlendModes 0..14 */

  ID3D11DepthStencilState  *ds_pass1_invert;
  ID3D11DepthStencilState  *ds_pass2_cover;
  ID3D11DepthStencilState  *ds_clip_push;
  ID3D11DepthStencilState  *ds_clip_pop;
  ID3D11DepthStencilState  *ds_stroke;
  ID3D11DepthStencilState  *ds_disabled;

  ID3D11SamplerState       *samp_linear;
  ID3D11SamplerState       *samp_clamp;
  IWICImagingFactory       *wic;
  bool                      com_init;

  /* Lazy pooled filter render targets (0 VRAM until first CMD_FILTER_BEGIN) */
  ID3D11Texture2D          *filt_msaa_tex[CF_FILTER_MAX_DEPTH];
  ID3D11RenderTargetView   *filt_msaa_rtv[CF_FILTER_MAX_DEPTH];
  ID3D11ShaderResourceView *filt_msaa_srv[CF_FILTER_MAX_DEPTH];
  ID3D11Texture2D          *filt_pp_tex[3];
  ID3D11RenderTargetView   *filt_pp_rtv[3];
  ID3D11ShaderResourceView *filt_pp_srv[3];
  bool                      filt_pp_ready;

  /* Lazy Stage3D / AGAL HLSL 5.0 pipeline resources */
  HMODULE                   s3d_hcomp;
  CfD3DCompileFn            s3d_compile_fn;
  bool                      s3d_compiler_tried;
  ID3D11Buffer             *s3d_vs_cb;
  ID3D11Buffer             *s3d_fs_cb;
  ID3D11RasterizerState    *s3d_rs[3][2];  /* [cull 0..2][scissor 0..1] */
  ID3D11DepthStencilState  *s3d_ds[8][2];  /* [cmp 0..7][depthMask 0..1] */
  ID3D11BlendState         *s3d_bs[10][10];/* [src 0..9][dst 0..9] */
  S3dGpuVB                  s3d_vbs[S3D_MAX_VBS];
  S3dGpuIB                  s3d_ibs[S3D_MAX_IBS];
  S3dGpuTex                 s3d_texs[S3D_MAX_TEXS];
  S3dGpuProg                s3d_progs[S3D_MAX_PROGS];

  GpuShape                 *shapes[65536];
  GpuTexture               *textures[65536];
} CfD3D11;

static CfD3D11 g_rd;

/* ---- Native Windows winmm Audio Ring (44100 Hz Stereo I16, 16 buffers) ---- */

#define CF_AUDIO_RING_SLOTS 16u

typedef struct {
  WAVEHDR  hdr;
  uint8_t *buf;
  size_t   cap;
  bool     prepared;
} CfAudioSlot;

static struct {
  HWAVEOUT    hwo;
  bool        active;
  uint32_t    cursor;
  CfAudioSlot slots[CF_AUDIO_RING_SLOTS];
} g_aud;

bool cf_audio_init(void) {
  if (g_aud.active && g_aud.hwo) return true;
  memset(&g_aud, 0, sizeof(g_aud));

  WAVEFORMATEX wfx;
  memset(&wfx, 0, sizeof(wfx));
  wfx.wFormatTag      = WAVE_FORMAT_PCM;
  wfx.nChannels       = 2;
  wfx.nSamplesPerSec  = 44100;
  wfx.wBitsPerSample  = 16;
  wfx.nBlockAlign     = (WORD)(wfx.nChannels * (wfx.wBitsPerSample / 8));
  wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;
  wfx.cbSize          = 0;

  MMRESULT mr = waveOutOpen(&g_aud.hwo, WAVE_MAPPER, &wfx, 0, 0, CALLBACK_NULL);
  if (mr != MMSYSERR_NOERROR || !g_aud.hwo) {
    g_aud.hwo = NULL;
    g_aud.active = false;
    return false;
  }
  g_aud.active = true;
  return true;
}

void cf_audio_submit_pcm(const uint8_t *pcm_i16_stereo, size_t byte_len) {
  if (!g_aud.active || !g_aud.hwo || !pcm_i16_stereo || byte_len == 0u) return;

  uint32_t chosen = CF_AUDIO_RING_SLOTS;
  for (uint32_t i = 0; i < CF_AUDIO_RING_SLOTS; i++) {
    uint32_t idx = (g_aud.cursor + i) % CF_AUDIO_RING_SLOTS;
    CfAudioSlot *s = &g_aud.slots[idx];
    if (!s->prepared || (s->hdr.dwFlags & WHDR_DONE) != 0u) {
      chosen = idx;
      break;
    }
  }
  if (chosen >= CF_AUDIO_RING_SLOTS) {
    /* All 16 ring buffers still playing; drop frame cleanly rather than stalling UI */
    return;
  }

  CfAudioSlot *slot = &g_aud.slots[chosen];
  if (slot->prepared) {
    waveOutUnprepareHeader(g_aud.hwo, &slot->hdr, (UINT)sizeof(WAVEHDR));
    slot->prepared = false;
  }

  if (slot->cap < byte_len) {
    uint8_t *nb = (uint8_t *)realloc(slot->buf, byte_len);
    if (!nb) return;
    slot->buf = nb;
    slot->cap = byte_len;
  }
  memcpy(slot->buf, pcm_i16_stereo, byte_len);

  memset(&slot->hdr, 0, sizeof(WAVEHDR));
  slot->hdr.lpData = (LPSTR)slot->buf;
  slot->hdr.dwBufferLength = (DWORD)byte_len;

  if (waveOutPrepareHeader(g_aud.hwo, &slot->hdr, (UINT)sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
    return;
  }
  slot->prepared = true;
  if (waveOutWrite(g_aud.hwo, &slot->hdr, (UINT)sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
    waveOutUnprepareHeader(g_aud.hwo, &slot->hdr, (UINT)sizeof(WAVEHDR));
    slot->prepared = false;
    return;
  }
  g_aud.cursor = (chosen + 1u) % CF_AUDIO_RING_SLOTS;
}

void cf_audio_reset(void) {
  if (g_aud.active && g_aud.hwo) {
    waveOutReset(g_aud.hwo);
    for (uint32_t i = 0; i < CF_AUDIO_RING_SLOTS; i++) {
      if (g_aud.slots[i].prepared) {
        waveOutUnprepareHeader(g_aud.hwo, &g_aud.slots[i].hdr, (UINT)sizeof(WAVEHDR));
        g_aud.slots[i].prepared = false;
      }
      memset(&g_aud.slots[i].hdr, 0, sizeof(WAVEHDR));
    }
  }
  g_aud.cursor = 0u;
}

void cf_audio_shutdown(void) {
  if (g_aud.hwo) {
    waveOutReset(g_aud.hwo);
    for (uint32_t i = 0; i < CF_AUDIO_RING_SLOTS; i++) {
      if (g_aud.slots[i].prepared) {
        waveOutUnprepareHeader(g_aud.hwo, &g_aud.slots[i].hdr, (UINT)sizeof(WAVEHDR));
        g_aud.slots[i].prepared = false;
      }
      free(g_aud.slots[i].buf);
      g_aud.slots[i].buf = NULL;
      g_aud.slots[i].cap = 0;
    }
    waveOutClose(g_aud.hwo);
    g_aud.hwo = NULL;
  }
  g_aud.active = false;
  g_aud.cursor = 0;
}

/* ---- Binary Reader Helpers ---- */

typedef struct {
  const uint8_t *p;
  size_t         len;
  size_t         pos;
} BufRd;

static bool rd_has(const BufRd *r, size_t n) { return r->pos + n <= r->len; }
static uint8_t rd_u8(BufRd *r) { return rd_has(r, 1) ? r->p[r->pos++] : 0u; }
static uint16_t rd_u16(BufRd *r) {
  if (!rd_has(r, 2)) { r->pos = r->len; return 0u; }
  uint16_t v = (uint16_t)r->p[r->pos] | ((uint16_t)r->p[r->pos + 1] << 8);
  r->pos += 2;
  return v;
}
static uint32_t rd_u32(BufRd *r) {
  if (!rd_has(r, 4)) { r->pos = r->len; return 0u; }
  uint32_t v = (uint32_t)r->p[r->pos] | ((uint32_t)r->p[r->pos + 1] << 8) |
               ((uint32_t)r->p[r->pos + 2] << 16) | ((uint32_t)r->p[r->pos + 3] << 24);
  r->pos += 4;
  return v;
}
static int32_t rd_i32(BufRd *r) {
  uint32_t u = rd_u32(r);
  int32_t v = 0;
  memcpy(&v, &u, sizeof(v));
  return v;
}
static uint64_t rd_u64(BufRd *r) {
  uint64_t lo = rd_u32(r);
  uint64_t hi = rd_u32(r);
  return lo | (hi << 32);
}
static float rd_f32(BufRd *r) {
  uint32_t u = rd_u32(r);
  float f = 0.0f;
  memcpy(&f, &u, sizeof(f));
  return f;
}

/* ---- Timing, Memory & 121-Byte Telemetry Helpers ---- */

double cf_now_ms(void) {
  static LARGE_INTEGER freq = {0};
  if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return ((double)t.QuadPart * 1000.0) / (double)freq.QuadPart;
}

void cf_query_memory_mb(double *working_set_mb, double *private_mb) {
  PROCESS_MEMORY_COUNTERS_EX pmc;
  memset(&pmc, 0, sizeof(pmc));
  pmc.cb = (DWORD)sizeof(pmc);
  double ws = 0.0, priv = 0.0;
  if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pmc, (DWORD)sizeof(pmc))) {
    ws = (double)pmc.WorkingSetSize / (1024.0 * 1024.0);
    priv = (double)pmc.PrivateUsage / (1024.0 * 1024.0);
  }
  if (working_set_mb) *working_set_mb = ws;
  if (private_mb) *private_mb = priv;
}

bool cf_decode_telemetry(const uint8_t *buf, size_t len, CfTelemetry *out) {
  if (!buf || !out || len < 113u) return false;
  BufRd r = { buf, len, 0 };
  out->swf_version           = rd_u8(&r);
  out->is_avm2               = rd_u8(&r);
  out->playing               = rd_u8(&r);
  out->compression           = rd_u8(&r);
  out->cur_frame             = rd_u32(&r);
  out->total_frames          = rd_u32(&r);
  out->stage_w               = rd_f32(&r);
  out->stage_h               = rd_f32(&r);
  out->frame_rate            = rd_f32(&r);
  out->active_nodes          = rd_u32(&r);
  out->draw_calls            = rd_u32(&r);
  out->visible_tris          = rd_u32(&r);
  out->visible_curves        = rd_u32(&r);
  out->cached_shapes         = rd_u32(&r);
  out->cached_textures       = rd_u32(&r);
  out->lru_used_bytes        = rd_u64(&r);
  out->lru_peak_bytes        = rd_u64(&r);
  out->lru_evictions         = rd_u32(&r);
  out->swf_shapes_total      = rd_u32(&r);
  out->swf_bitmaps_total     = rd_u32(&r);
  out->swf_sprites_total     = rd_u32(&r);
  out->avm1_tag_count        = rd_u32(&r);
  out->avm2_abc_count        = rd_u32(&r);
  out->state_bytes_len       = rd_u32(&r);
  out->vm_mode               = rd_u8(&r);
  out->vm_trace_count        = rd_u32(&r);
  out->vm_ops_executed       = rd_u32(&r);
  out->audio_active_channels = rd_u32(&r); /* offset 101 */
  out->filter_pass_count     = rd_u32(&r); /* offset 105 */
  out->stage3d_draw_calls    = rd_u32(&r); /* offset 109 */
  if (len >= 121u) {
    out->child_swf_count     = rd_u32(&r); /* offset 113 */
    out->pending_io_count    = rd_u32(&r); /* offset 117 */
  } else {
    out->child_swf_count     = 0u;
    out->pending_io_count    = 0u;
  }
  return true;
}

/* ---- Shader Discovery & Compilation ---- */

static char *read_text_file(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
  long sz = ftell(f);
  if (sz <= 0) { fclose(f); return NULL; }
  fseek(f, 0, SEEK_SET);
  char *buf = (char *)malloc((size_t)sz + 1u);
  if (!buf) { fclose(f); return NULL; }
  size_t n = fread(buf, 1, (size_t)sz, f);
  fclose(f);
  buf[n] = '\0';
  return buf;
}

static char *find_shader_source(const char *explicit_path) {
  if (explicit_path && explicit_path[0]) {
    char *s = read_text_file(explicit_path);
    if (s) return s;
  }
  static const char *const rels[] = {
    "host/shaders/flash.hlsl",
    "../host/shaders/flash.hlsl",
    "../../host/shaders/flash.hlsl",
    "shaders/flash.hlsl",
    "flash.hlsl"
  };
  for (size_t i = 0; i < sizeof(rels) / sizeof(rels[0]); i++) {
    char *s = read_text_file(rels[i]);
    if (s) return s;
  }
  char exe[512];
  DWORD len = GetModuleFileNameA(NULL, exe, (DWORD)sizeof(exe));
  if (len > 0 && len < sizeof(exe)) {
    char *sl = strrchr(exe, '\\');
    if (sl) {
      *sl = '\0';
      char p[1024];
      snprintf(p, sizeof(p), "%s\\..\\host\\shaders\\flash.hlsl", exe);
      char *s = read_text_file(p);
      if (s) return s;
      snprintf(p, sizeof(p), "%s\\host\\shaders\\flash.hlsl", exe);
      s = read_text_file(p);
      if (s) return s;
    }
  }
  fprintf(stderr, "CleverFlash D3D11: could not locate host/shaders/flash.hlsl\n");
  return NULL;
}

static ID3DBlob *compile_hlsl(CfD3DCompileFn fn, const char *src, size_t len,
                              const char *name, const char *entry,
                              const char *target, UINT flags) {
  ID3DBlob *blob = NULL, *err = NULL;
  HRESULT hr = fn(src, len, name, NULL, NULL, entry, target, flags, 0, &blob, &err);
  if (FAILED(hr) || !blob) {
    fprintf(stderr, "CleverFlash HLSL compile failed (%s/%s): %s\n",
            entry, target, err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "unknown");
    SAFE_RELEASE(ID3D10Blob, err);
    SAFE_RELEASE(ID3D10Blob, blob);
    return NULL;
  }
  SAFE_RELEASE(ID3D10Blob, err);
  return blob;
}

static CfD3DCompileFn ensure_s3d_compiler(void) {
  if (g_rd.s3d_compile_fn) return g_rd.s3d_compile_fn;
  if (g_rd.s3d_compiler_tried) return NULL;
  g_rd.s3d_compiler_tried = true;
  g_rd.s3d_hcomp = LoadLibraryA("d3dcompiler_47.dll");
  if (!g_rd.s3d_hcomp) g_rd.s3d_hcomp = LoadLibraryA("d3dcompiler_46.dll");
  if (!g_rd.s3d_hcomp) return NULL;
  FARPROC sym = GetProcAddress(g_rd.s3d_hcomp, "D3DCompile");
  if (sym) memcpy(&g_rd.s3d_compile_fn, &sym, sizeof(g_rd.s3d_compile_fn));
  return g_rd.s3d_compile_fn;
}

/* ---- Resource Cleanup Helpers ---- */

static void free_gpu_shape(GpuShape *s) {
  if (!s) return;
  uint16_t llim = (s->layer_cap > s->layer_count) ? s->layer_cap : s->layer_count;
  for (uint16_t li = 0; li < llim; li++) {
    GpuShapeLayer *l = &s->layers[li];
    uint16_t flim = (l->fill_cap > l->fill_count) ? l->fill_cap : l->fill_count;
    for (uint16_t fi = 0; fi < flim; fi++) {
      SAFE_RELEASE(ID3D11Buffer, l->fills[fi].vb);
    }
    free(l->fills);
    uint16_t slim = (l->stroke_cap > l->stroke_count) ? l->stroke_cap : l->stroke_count;
    for (uint16_t si = 0; si < slim; si++) {
      SAFE_RELEASE(ID3D11Buffer, l->strokes[si].vb);
    }
    free(l->strokes);
  }
  free(s->layers);
  free(s);
}

static void free_gpu_texture(GpuTexture *t) {
  if (!t) return;
  SAFE_RELEASE(ID3D11ShaderResourceView, t->srv);
  SAFE_RELEASE(ID3D11Texture2D, t->tex);
  free(t);
}

static void clear_s3d_resources(void) {
  for (uint32_t i = 0; i < S3D_MAX_VBS; i++) {
    SAFE_RELEASE(ID3D11Buffer, g_rd.s3d_vbs[i].buf);
    memset(&g_rd.s3d_vbs[i], 0, sizeof(g_rd.s3d_vbs[i]));
  }
  for (uint32_t i = 0; i < S3D_MAX_IBS; i++) {
    SAFE_RELEASE(ID3D11Buffer, g_rd.s3d_ibs[i].buf);
    memset(&g_rd.s3d_ibs[i], 0, sizeof(g_rd.s3d_ibs[i]));
  }
  for (uint32_t i = 0; i < S3D_MAX_TEXS; i++) {
    SAFE_RELEASE(ID3D11ShaderResourceView, g_rd.s3d_texs[i].srv);
    SAFE_RELEASE(ID3D11Texture2D, g_rd.s3d_texs[i].tex);
    memset(&g_rd.s3d_texs[i], 0, sizeof(g_rd.s3d_texs[i]));
  }
  for (uint32_t i = 0; i < S3D_MAX_PROGS; i++) {
    SAFE_RELEASE(ID3D11InputLayout, g_rd.s3d_progs[i].cached_il);
    SAFE_RELEASE(ID3D10Blob, g_rd.s3d_progs[i].vs_blob);
    SAFE_RELEASE(ID3D11VertexShader, g_rd.s3d_progs[i].vs);
    SAFE_RELEASE(ID3D11PixelShader, g_rd.s3d_progs[i].ps);
    memset(&g_rd.s3d_progs[i], 0, sizeof(g_rd.s3d_progs[i]));
  }
}

void cf_d3d11_clear_resources(void) {
  for (uint32_t i = 0; i < 65536u; i++) {
    if (g_rd.shapes[i]) { free_gpu_shape(g_rd.shapes[i]); g_rd.shapes[i] = NULL; }
    if (g_rd.textures[i]) { free_gpu_texture(g_rd.textures[i]); g_rd.textures[i] = NULL; }
  }
  clear_s3d_resources();
}

/* ---- Lazy Pooled Offscreen Filter Target Management ---- */

static void release_filter_pool(void) {
  for (uint32_t i = 0; i < CF_FILTER_MAX_DEPTH; i++) {
    SAFE_RELEASE(ID3D11ShaderResourceView, g_rd.filt_msaa_srv[i]);
    SAFE_RELEASE(ID3D11RenderTargetView, g_rd.filt_msaa_rtv[i]);
    SAFE_RELEASE(ID3D11Texture2D, g_rd.filt_msaa_tex[i]);
  }
  for (uint32_t i = 0; i < 3u; i++) {
    SAFE_RELEASE(ID3D11ShaderResourceView, g_rd.filt_pp_srv[i]);
    SAFE_RELEASE(ID3D11RenderTargetView, g_rd.filt_pp_rtv[i]);
    SAFE_RELEASE(ID3D11Texture2D, g_rd.filt_pp_tex[i]);
  }
  g_rd.filt_pp_ready = false;
}

static bool ensure_filter_level(uint32_t lvl) {
  if (lvl >= CF_FILTER_MAX_DEPTH || !g_rd.device) return false;

  if (!g_rd.filt_pp_ready) {
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof(td));
    td.Width = g_rd.width;
    td.Height = g_rd.height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.SampleDesc.Quality = 0;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    for (uint32_t i = 0; i < 3u; i++) {
      if (FAILED(ID3D11Device_CreateTexture2D(g_rd.device, &td, NULL, &g_rd.filt_pp_tex[i]))) {
        release_filter_pool();
        return false;
      }
      if (FAILED(ID3D11Device_CreateRenderTargetView(g_rd.device, (ID3D11Resource *)g_rd.filt_pp_tex[i], NULL, &g_rd.filt_pp_rtv[i]))) {
        release_filter_pool();
        return false;
      }
      if (FAILED(ID3D11Device_CreateShaderResourceView(g_rd.device, (ID3D11Resource *)g_rd.filt_pp_tex[i], NULL, &g_rd.filt_pp_srv[i]))) {
        release_filter_pool();
        return false;
      }
    }
    g_rd.filt_pp_ready = true;
  }

  if (!g_rd.filt_msaa_tex[lvl]) {
    D3D11_TEXTURE2D_DESC mtd;
    memset(&mtd, 0, sizeof(mtd));
    mtd.Width = g_rd.width;
    mtd.Height = g_rd.height;
    mtd.MipLevels = 1;
    mtd.ArraySize = 1;
    mtd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    mtd.SampleDesc.Count = g_rd.msaa_samples;
    mtd.SampleDesc.Quality = 0;
    mtd.Usage = D3D11_USAGE_DEFAULT;
    mtd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    if (FAILED(ID3D11Device_CreateTexture2D(g_rd.device, &mtd, NULL, &g_rd.filt_msaa_tex[lvl]))) {
      return false;
    }
    if (FAILED(ID3D11Device_CreateRenderTargetView(g_rd.device, (ID3D11Resource *)g_rd.filt_msaa_tex[lvl], NULL, &g_rd.filt_msaa_rtv[lvl]))) {
      SAFE_RELEASE(ID3D11Texture2D, g_rd.filt_msaa_tex[lvl]);
      return false;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC srvd;
    memset(&srvd, 0, sizeof(srvd));
    srvd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    if (g_rd.msaa_samples > 1) {
      srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
    } else {
      srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
      srvd.Texture2D.MipLevels = 1;
    }
    if (FAILED(ID3D11Device_CreateShaderResourceView(g_rd.device, (ID3D11Resource *)g_rd.filt_msaa_tex[lvl], &srvd, &g_rd.filt_msaa_srv[lvl]))) {
      SAFE_RELEASE(ID3D11RenderTargetView, g_rd.filt_msaa_rtv[lvl]);
      SAFE_RELEASE(ID3D11Texture2D, g_rd.filt_msaa_tex[lvl]);
      return false;
    }
    const float transparent[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    ID3D11DeviceContext_ClearRenderTargetView(g_rd.ctx, g_rd.filt_msaa_rtv[lvl], transparent);
  }
  return true;
}

/* ---- Render Target & 4x MSAA Depth/Stencil Allocation ---- */

static bool create_targets(uint32_t w, uint32_t h) {
  release_filter_pool();
  SAFE_RELEASE(ID3D11RenderTargetView, g_rd.msaa_rtv);
  SAFE_RELEASE(ID3D11Texture2D, g_rd.msaa_rt);
  SAFE_RELEASE(ID3D11DepthStencilView, g_rd.msaa_dsv);
  SAFE_RELEASE(ID3D11Texture2D, g_rd.msaa_ds);
  SAFE_RELEASE(ID3D11Texture2D, g_rd.resolve_tex);

  g_rd.width = w > 0 ? w : 800;
  g_rd.height = h > 0 ? h : 500;

  D3D11_TEXTURE2D_DESC td;
  memset(&td, 0, sizeof(td));
  td.Width = g_rd.width;
  td.Height = g_rd.height;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  td.SampleDesc.Count = g_rd.msaa_samples;
  td.SampleDesc.Quality = 0;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET;

  if (FAILED(ID3D11Device_CreateTexture2D(g_rd.device, &td, NULL, &g_rd.msaa_rt))) {
    return false;
  }
  if (FAILED(ID3D11Device_CreateRenderTargetView(g_rd.device, (ID3D11Resource *)g_rd.msaa_rt, NULL, &g_rd.msaa_rtv))) {
    return false;
  }

  D3D11_TEXTURE2D_DESC dsd;
  memset(&dsd, 0, sizeof(dsd));
  dsd.Width = g_rd.width;
  dsd.Height = g_rd.height;
  dsd.MipLevels = 1;
  dsd.ArraySize = 1;
  dsd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
  dsd.SampleDesc.Count = g_rd.msaa_samples;
  dsd.SampleDesc.Quality = 0;
  dsd.Usage = D3D11_USAGE_DEFAULT;
  dsd.BindFlags = D3D11_BIND_DEPTH_STENCIL;

  if (FAILED(ID3D11Device_CreateTexture2D(g_rd.device, &dsd, NULL, &g_rd.msaa_ds))) {
    return false;
  }
  if (FAILED(ID3D11Device_CreateDepthStencilView(g_rd.device, (ID3D11Resource *)g_rd.msaa_ds, NULL, &g_rd.msaa_dsv))) {
    return false;
  }

  if (!g_rd.swapchain) {
    D3D11_TEXTURE2D_DESC rtd = td;
    rtd.SampleDesc.Count = 1;
    rtd.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(ID3D11Device_CreateTexture2D(g_rd.device, &rtd, NULL, &g_rd.resolve_tex))) {
      return false;
    }
  }
  return true;
}

static ID3D11DepthStencilState *make_ds_state(
    uint8_t read_mask, uint8_t write_mask,
    D3D11_COMPARISON_FUNC func, D3D11_STENCIL_OP pass_op) {
  D3D11_DEPTH_STENCIL_DESC d;
  memset(&d, 0, sizeof(d));
  d.DepthEnable = FALSE;
  d.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
  d.DepthFunc = D3D11_COMPARISON_ALWAYS;
  d.StencilEnable = TRUE;
  d.StencilReadMask = read_mask;
  d.StencilWriteMask = write_mask;
  d.FrontFace.StencilFailOp = D3D11_STENCIL_OP_KEEP;
  d.FrontFace.StencilDepthFailOp = D3D11_STENCIL_OP_KEEP;
  d.FrontFace.StencilPassOp = pass_op;
  d.FrontFace.StencilFunc = func;
  d.BackFace = d.FrontFace;
  ID3D11DepthStencilState *st = NULL;
  ID3D11Device_CreateDepthStencilState(g_rd.device, &d, &st);
  return st;
}

static ID3D11BlendState *make_blend_state(
    D3D11_BLEND src, D3D11_BLEND dst, D3D11_BLEND_OP op,
    D3D11_BLEND src_a, D3D11_BLEND dst_a, D3D11_BLEND_OP op_a) {
  D3D11_BLEND_DESC bnd;
  memset(&bnd, 0, sizeof(bnd));
  bnd.RenderTarget[0].BlendEnable = TRUE;
  bnd.RenderTarget[0].SrcBlend = src;
  bnd.RenderTarget[0].DestBlend = dst;
  bnd.RenderTarget[0].BlendOp = op;
  bnd.RenderTarget[0].SrcBlendAlpha = src_a;
  bnd.RenderTarget[0].DestBlendAlpha = dst_a;
  bnd.RenderTarget[0].BlendOpAlpha = op_a;
  bnd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  ID3D11BlendState *bs = NULL;
  ID3D11Device_CreateBlendState(g_rd.device, &bnd, &bs);
  return bs;
}

static ID3D11BlendState *get_flash_blend_state(uint8_t mode) {
  if (mode > 14u || !g_rd.bs_blend[mode]) return g_rd.bs_blend[0];
  return g_rd.bs_blend[mode];
}

static void init_flash_blend_states(void) {
  /* All 2D cover/stroke & filter composite outputs are premultiplied RGBA! */
  /* 0/1: normal, 2: layer */
  ID3D11BlendState *norm = make_blend_state(
    D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD,
    D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD);
  g_rd.bs_blend[0] = norm;
  g_rd.bs_blend[1] = make_blend_state(
    D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD,
    D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD);
  g_rd.bs_blend[2] = make_blend_state(
    D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD,
    D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD);
  /* 3: multiply -> (S*a)*D + D*(1-a) = lerp(D, S*D, a); preserve D_a in offscreen filter RTs */
  g_rd.bs_blend[3] = make_blend_state(
    D3D11_BLEND_DEST_COLOR, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD,
    D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD);
  /* 4: screen -> (S*a) + D*(1 - S*a) = lerp(D, S + D - S*D, a) */
  g_rd.bs_blend[4] = make_blend_state(
    D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_COLOR, D3D11_BLEND_OP_ADD,
    D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD);
  /* 5: lighten -> max(P, D) */
  g_rd.bs_blend[5] = make_blend_state(
    D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_MAX,
    D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD);
  /* 6: darken -> min(P, D) */
  g_rd.bs_blend[6] = make_blend_state(
    D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_MIN,
    D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD);
  /* 7: difference -> P*(1-D) + D*(1-P) (zero-stall symmetric XOR approximation) */
  g_rd.bs_blend[7] = make_blend_state(
    D3D11_BLEND_INV_DEST_COLOR, D3D11_BLEND_INV_SRC_COLOR, D3D11_BLEND_OP_ADD,
    D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD);
  /* 8: add -> P + D */
  g_rd.bs_blend[8] = make_blend_state(
    D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD,
    D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD);
  /* 9: subtract -> max(0, D - P) */
  g_rd.bs_blend[9] = make_blend_state(
    D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_REV_SUBTRACT,
    D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD);
  /* 10: invert -> P*(1-D) + D*(1-a) */
  g_rd.bs_blend[10] = make_blend_state(
    D3D11_BLEND_INV_DEST_COLOR, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD,
    D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD);
  /* 11: alpha -> D * a */
  g_rd.bs_blend[11] = make_blend_state(
    D3D11_BLEND_ZERO, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_OP_ADD,
    D3D11_BLEND_ZERO, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_OP_ADD);
  /* 12: erase -> D * (1 - a) */
  g_rd.bs_blend[12] = make_blend_state(
    D3D11_BLEND_ZERO, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD,
    D3D11_BLEND_ZERO, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD);
  /* 13: overlay -> D*(1 + P) zero-stall contrast boost; preserve D_a in offscreen filter RTs */
  g_rd.bs_blend[13] = make_blend_state(
    D3D11_BLEND_DEST_COLOR, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD,
    D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD);
  /* 14: hardlight -> P + D*(1 - P) zero-stall screen/highlight approximation */
  g_rd.bs_blend[14] = make_blend_state(
    D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_COLOR, D3D11_BLEND_OP_ADD,
    D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD);
}

bool cf_d3d11_init(void *hwnd_or_null, uint32_t width, uint32_t height, const char *shader_path) {
  memset(&g_rd, 0, sizeof(g_rd));
  g_rd.hwnd = (HWND)hwnd_or_null;

  if (SUCCEEDED(CoInitializeEx(NULL, COINIT_APARTMENTTHREADED))) {
    g_rd.com_init = true;
  }
  CoCreateInstance(&kCLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER,
                   &kIID_IWICImagingFactory, (void **)&g_rd.wic);

  D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_0 };
  D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
  HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0,
                                 fls, 1, D3D11_SDK_VERSION,
                                 &g_rd.device, &got, &g_rd.ctx);
  if (FAILED(hr)) {
    hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0,
                           fls, 1, D3D11_SDK_VERSION,
                           &g_rd.device, &got, &g_rd.ctx);
  }
  if (FAILED(hr) || !g_rd.device) {
    fprintf(stderr, "CleverFlash D3D11: D3D11CreateDevice failed (hr=0x%08lx)\n", (unsigned long)hr);
    return false;
  }

  UINT q4 = 0;
  if (SUCCEEDED(ID3D11Device_CheckMultisampleQualityLevels(g_rd.device, DXGI_FORMAT_B8G8R8A8_UNORM, 4, &q4)) && q4 > 0) {
    g_rd.msaa_samples = 4;
  } else {
    g_rd.msaa_samples = 1;
  }

  if (g_rd.hwnd) {
    IDXGIDevice *dxgi_dev = NULL;
    IDXGIAdapter *adapter = NULL;
    IDXGIFactory *factory = NULL;
    if (SUCCEEDED(ID3D11Device_QueryInterface(g_rd.device, &kIID_IDXGIDevice, (void **)&dxgi_dev))) {
      if (SUCCEEDED(IDXGIDevice_GetAdapter(dxgi_dev, &adapter))) {
        if (SUCCEEDED(IDXGIAdapter_GetParent(adapter, &kIID_IDXGIFactory, (void **)&factory))) {
          DXGI_SWAP_CHAIN_DESC scd;
          memset(&scd, 0, sizeof(scd));
          scd.BufferCount = 2;
          scd.BufferDesc.Width = width;
          scd.BufferDesc.Height = height;
          scd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
          scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
          scd.OutputWindow = g_rd.hwnd;
          scd.SampleDesc.Count = 1;
          scd.Windowed = TRUE;
          scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
          IDXGIFactory_CreateSwapChain(factory, (IUnknown *)g_rd.device, &scd, &g_rd.swapchain);
          SAFE_RELEASE(IDXGIFactory, factory);
        }
        SAFE_RELEASE(IDXGIAdapter, adapter);
      }
      SAFE_RELEASE(IDXGIDevice, dxgi_dev);
    }
    if (!g_rd.swapchain) {
      fprintf(stderr, "CleverFlash D3D11: CreateSwapChain failed\n");
      return false;
    }
  }

  if (!create_targets(width, height)) return false;

  /* Compile flash.hlsl and immediately unload d3dcompiler_47.dll (~4.5 MB saved for non-Stage3D SWFs!) */
  char *src = find_shader_source(shader_path);
  if (!src) return false;
  size_t src_len = strlen(src);
  HMODULE hcomp = LoadLibraryA("d3dcompiler_47.dll");
  if (!hcomp) hcomp = LoadLibraryA("d3dcompiler_46.dll");
  if (!hcomp) { free(src); fprintf(stderr, "CleverFlash: d3dcompiler_47.dll missing\n"); return false; }
  CfD3DCompileFn cfn = NULL;
  FARPROC sym = GetProcAddress(hcomp, "D3DCompile");
  memcpy(&cfn, &sym, sizeof(cfn));

  bool ok = (cfn != NULL);
  ID3DBlob *b = NULL;
  const UINT fl = CF_D3DCOMPILE_STRICT | CF_D3DCOMPILE_OPT3;

  if (ok) {
    b = compile_hlsl(cfn, src, src_len, "flash.hlsl", "vs_stencil", "vs_5_0", fl);
    if (!b || FAILED(ID3D11Device_CreateVertexShader(g_rd.device, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_rd.vs_stencil))) ok = false;
    if (ok) {
      D3D11_INPUT_ELEMENT_DESC ie = { "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 };
      if (FAILED(ID3D11Device_CreateInputLayout(g_rd.device, &ie, 1, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), &g_rd.il_stencil))) ok = false;
    }
    SAFE_RELEASE(ID3D10Blob, b);
  }
  if (ok) {
    b = compile_hlsl(cfn, src, src_len, "flash.hlsl", "ps_stencil", "ps_5_0", fl);
    if (!b || FAILED(ID3D11Device_CreatePixelShader(g_rd.device, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_rd.ps_stencil))) ok = false;
    SAFE_RELEASE(ID3D10Blob, b);
  }
  if (ok) {
    b = compile_hlsl(cfn, src, src_len, "flash.hlsl", "vs_cover", "vs_5_0", fl);
    if (!b || FAILED(ID3D11Device_CreateVertexShader(g_rd.device, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_rd.vs_cover))) ok = false;
    SAFE_RELEASE(ID3D10Blob, b);
  }
  if (ok) {
    b = compile_hlsl(cfn, src, src_len, "flash.hlsl", "ps_cover", "ps_5_0", fl);
    if (!b || FAILED(ID3D11Device_CreatePixelShader(g_rd.device, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_rd.ps_cover))) ok = false;
    SAFE_RELEASE(ID3D10Blob, b);
  }
  if (ok) {
    b = compile_hlsl(cfn, src, src_len, "flash.hlsl", "vs_stroke", "vs_5_0", fl);
    if (!b || FAILED(ID3D11Device_CreateVertexShader(g_rd.device, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_rd.vs_stroke))) ok = false;
    if (ok) {
      D3D11_INPUT_ELEMENT_DESC ie = { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 };
      if (FAILED(ID3D11Device_CreateInputLayout(g_rd.device, &ie, 1, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), &g_rd.il_stroke))) ok = false;
    }
    SAFE_RELEASE(ID3D10Blob, b);
  }
  if (ok) {
    b = compile_hlsl(cfn, src, src_len, "flash.hlsl", "ps_stroke", "ps_5_0", fl);
    if (!b || FAILED(ID3D11Device_CreatePixelShader(g_rd.device, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_rd.ps_stroke))) ok = false;
    SAFE_RELEASE(ID3D10Blob, b);
  }
  if (ok) {
    b = compile_hlsl(cfn, src, src_len, "flash.hlsl", "vs_fullscreen", "vs_5_0", fl);
    if (!b || FAILED(ID3D11Device_CreateVertexShader(g_rd.device, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_rd.vs_full))) ok = false;
    SAFE_RELEASE(ID3D10Blob, b);
  }
  if (ok) {
    b = compile_hlsl(cfn, src, src_len, "flash.hlsl", "ps_noop", "ps_5_0", fl);
    if (!b || FAILED(ID3D11Device_CreatePixelShader(g_rd.device, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_rd.ps_noop))) ok = false;
    SAFE_RELEASE(ID3D10Blob, b);
  }
  /* GPU Filter post-process shaders */
  if (ok) {
    b = compile_hlsl(cfn, src, src_len, "flash.hlsl", "VS_Fullscreen", "vs_5_0", fl);
    if (!b || FAILED(ID3D11Device_CreateVertexShader(g_rd.device, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_rd.vs_filt_full))) ok = false;
    SAFE_RELEASE(ID3D10Blob, b);
  }
  if (ok) {
    b = compile_hlsl(cfn, src, src_len, "flash.hlsl", "VS_FilterRect", "vs_5_0", fl);
    if (!b || FAILED(ID3D11Device_CreateVertexShader(g_rd.device, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_rd.vs_filt_rect))) ok = false;
    SAFE_RELEASE(ID3D10Blob, b);
  }
  if (ok) {
    b = compile_hlsl(cfn, src, src_len, "flash.hlsl", "PS_FilterClear", "ps_5_0", fl);
    if (!b || FAILED(ID3D11Device_CreatePixelShader(g_rd.device, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_rd.ps_filt_clear))) ok = false;
    SAFE_RELEASE(ID3D10Blob, b);
  }
  if (ok) {
    b = compile_hlsl(cfn, src, src_len, "flash.hlsl", "PS_FilterResolveMS", "ps_5_0", fl);
    if (!b || FAILED(ID3D11Device_CreatePixelShader(g_rd.device, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_rd.ps_filt_resolve_ms))) ok = false;
    SAFE_RELEASE(ID3D10Blob, b);
  }
  if (ok) {
    b = compile_hlsl(cfn, src, src_len, "flash.hlsl", "PS_FilterResolve1x", "ps_5_0", fl);
    if (!b || FAILED(ID3D11Device_CreatePixelShader(g_rd.device, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_rd.ps_filt_resolve_1x))) ok = false;
    SAFE_RELEASE(ID3D10Blob, b);
  }
  if (ok) {
    b = compile_hlsl(cfn, src, src_len, "flash.hlsl", "PS_FilterBlur", "ps_5_0", fl);
    if (!b || FAILED(ID3D11Device_CreatePixelShader(g_rd.device, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_rd.ps_filt_blur))) ok = false;
    SAFE_RELEASE(ID3D10Blob, b);
  }
  if (ok) {
    b = compile_hlsl(cfn, src, src_len, "flash.hlsl", "PS_FilterGlowShadow", "ps_5_0", fl);
    if (!b || FAILED(ID3D11Device_CreatePixelShader(g_rd.device, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_rd.ps_filt_glow))) ok = false;
    SAFE_RELEASE(ID3D10Blob, b);
  }
  if (ok) {
    b = compile_hlsl(cfn, src, src_len, "flash.hlsl", "PS_FilterColorMatrix", "ps_5_0", fl);
    if (!b || FAILED(ID3D11Device_CreatePixelShader(g_rd.device, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_rd.ps_filt_cmat))) ok = false;
    SAFE_RELEASE(ID3D10Blob, b);
  }
  if (ok) {
    b = compile_hlsl(cfn, src, src_len, "flash.hlsl", "PS_FilterConvolution", "ps_5_0", fl);
    if (!b || FAILED(ID3D11Device_CreatePixelShader(g_rd.device, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_rd.ps_filt_conv))) ok = false;
    SAFE_RELEASE(ID3D10Blob, b);
  }
  if (ok) {
    b = compile_hlsl(cfn, src, src_len, "flash.hlsl", "PS_FilterDisplacement", "ps_5_0", fl);
    if (!b || FAILED(ID3D11Device_CreatePixelShader(g_rd.device, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_rd.ps_filt_disp))) ok = false;
    SAFE_RELEASE(ID3D10Blob, b);
  }
  if (ok) {
    b = compile_hlsl(cfn, src, src_len, "flash.hlsl", "PS_FilterGradientGlow", "ps_5_0", fl);
    if (!b || FAILED(ID3D11Device_CreatePixelShader(g_rd.device, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_rd.ps_filt_grad))) ok = false;
    SAFE_RELEASE(ID3D10Blob, b);
  }
  if (ok) {
    b = compile_hlsl(cfn, src, src_len, "flash.hlsl", "PS_FilterComposite", "ps_5_0", fl);
    if (!b || FAILED(ID3D11Device_CreatePixelShader(g_rd.device, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &g_rd.ps_filt_comp))) ok = false;
    SAFE_RELEASE(ID3D10Blob, b);
  }

  FreeLibrary(hcomp);
  free(src);
  if (!ok) return false;

  /* Constant Buffers */
  D3D11_BUFFER_DESC cbd;
  memset(&cbd, 0, sizeof(cbd));
  cbd.ByteWidth = (UINT)sizeof(FlashDrawCB);
  cbd.Usage = D3D11_USAGE_DYNAMIC;
  cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  if (FAILED(ID3D11Device_CreateBuffer(g_rd.device, &cbd, NULL, &g_rd.draw_cb))) return false;

  cbd.ByteWidth = (UINT)sizeof(FlashFilterCB);
  if (FAILED(ID3D11Device_CreateBuffer(g_rd.device, &cbd, NULL, &g_rd.filter_cb))) return false;

  /* Rasterizer (no backface cull, 4x MSAA enabled; plus scissored variant for tight filter rects) */
  D3D11_RASTERIZER_DESC rsd;
  memset(&rsd, 0, sizeof(rsd));
  rsd.FillMode = D3D11_FILL_SOLID;
  rsd.CullMode = D3D11_CULL_NONE;
  rsd.DepthClipEnable = FALSE;
  rsd.MultisampleEnable = (g_rd.msaa_samples > 1) ? TRUE : FALSE;
  ID3D11Device_CreateRasterizerState(g_rd.device, &rsd, &g_rd.rs_nocull);
  rsd.ScissorEnable = TRUE;
  ID3D11Device_CreateRasterizerState(g_rd.device, &rsd, &g_rd.rs_nocull_scissor);

  /* Blend states: no-write (stencil), opaque (filter internal), and all 14 Flash BlendModes */
  D3D11_BLEND_DESC bnd;
  memset(&bnd, 0, sizeof(bnd));
  bnd.RenderTarget[0].RenderTargetWriteMask = 0;
  ID3D11Device_CreateBlendState(g_rd.device, &bnd, &g_rd.bs_none);

  memset(&bnd, 0, sizeof(bnd));
  bnd.RenderTarget[0].BlendEnable = FALSE;
  bnd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  ID3D11Device_CreateBlendState(g_rd.device, &bnd, &g_rd.bs_opaque);

  init_flash_blend_states();

  /* 5 Formally-Verified Hardware Stencil States + Disabled state for filter passes */
  g_rd.ds_pass1_invert = make_ds_state(0xFEu, 0x01u, D3D11_COMPARISON_EQUAL, D3D11_STENCIL_OP_INVERT);
  g_rd.ds_pass2_cover  = make_ds_state(0xFFu, 0x01u, D3D11_COMPARISON_EQUAL, D3D11_STENCIL_OP_ZERO);
  g_rd.ds_clip_push    = make_ds_state(0xFFu, 0xFFu, D3D11_COMPARISON_EQUAL, D3D11_STENCIL_OP_INCR);
  g_rd.ds_clip_pop     = make_ds_state(0xFFu, 0xFFu, D3D11_COMPARISON_LESS,  D3D11_STENCIL_OP_REPLACE);
  g_rd.ds_stroke       = make_ds_state(0xFEu, 0x00u, D3D11_COMPARISON_EQUAL, D3D11_STENCIL_OP_KEEP);

  D3D11_DEPTH_STENCIL_DESC dsd_off;
  memset(&dsd_off, 0, sizeof(dsd_off));
  dsd_off.DepthEnable = FALSE;
  dsd_off.StencilEnable = FALSE;
  ID3D11Device_CreateDepthStencilState(g_rd.device, &dsd_off, &g_rd.ds_disabled);

  /* Samplers: wrap (bitmap fills) and clamp (filter post-process) */
  D3D11_SAMPLER_DESC sd;
  memset(&sd, 0, sizeof(sd));
  sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  sd.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
  sd.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
  sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
  sd.MaxLOD = D3D11_FLOAT32_MAX;
  ID3D11Device_CreateSamplerState(g_rd.device, &sd, &g_rd.samp_linear);

  sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
  sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
  sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  ID3D11Device_CreateSamplerState(g_rd.device, &sd, &g_rd.samp_clamp);

  return true;
}

bool cf_d3d11_resize(uint32_t width, uint32_t height) {
  if (!g_rd.device || !g_rd.ctx) return true;
  if (width == 0 || height == 0) return true;
  if (width == g_rd.width && height == g_rd.height) return true;
  if (g_rd.swapchain) {
    ID3D11DeviceContext_OMSetRenderTargets(g_rd.ctx, 0, NULL, NULL);
    if (FAILED(IDXGISwapChain_ResizeBuffers(g_rd.swapchain, 0, width, height, DXGI_FORMAT_UNKNOWN, 0))) {
      return false;
    }
  }
  return create_targets(width, height);
}

/* ---- Texture Upload (RGBA8 + Native Windows WIC JPEG Decoder) ---- */

static void upload_rgba_texture(uint16_t tex_id, uint32_t w, uint32_t h, const uint8_t *rgba) {
  if (w == 0 || h == 0 || !rgba) return;
  if (g_rd.textures[tex_id]) { free_gpu_texture(g_rd.textures[tex_id]); g_rd.textures[tex_id] = NULL; }

  D3D11_TEXTURE2D_DESC td;
  memset(&td, 0, sizeof(td));
  td.Width = w;
  td.Height = h;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_IMMUTABLE;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

  D3D11_SUBRESOURCE_DATA init;
  memset(&init, 0, sizeof(init));
  init.pSysMem = rgba;
  init.SysMemPitch = w * 4u;

  ID3D11Texture2D *tex = NULL;
  ID3D11ShaderResourceView *srv = NULL;
  if (FAILED(ID3D11Device_CreateTexture2D(g_rd.device, &td, &init, &tex))) return;
  if (FAILED(ID3D11Device_CreateShaderResourceView(g_rd.device, (ID3D11Resource *)tex, NULL, &srv))) {
    SAFE_RELEASE(ID3D11Texture2D, tex);
    return;
  }
  GpuTexture *gt = (GpuTexture *)calloc(1, sizeof(GpuTexture));
  gt->tex_id = tex_id;
  gt->width = w;
  gt->height = h;
  gt->tex = tex;
  gt->srv = srv;
  g_rd.textures[tex_id] = gt;
}

/* SWF DefineBitsJPEG3/JPEG4 stores premultiplied RGB in JPEG + separate zlib alpha.
 * Unpremultiply back to straight RGBA8 so flash.hlsl CXFORM + premul output matches DefineBitsLossless2. */
static inline uint8_t cf_unpremul_u8(uint8_t c, uint8_t a) {
  if (a == 0u) return 0u;
  if (a == 255u) return c;
  uint32_t v = ((uint32_t)c * 255u + ((uint32_t)a >> 1u)) / (uint32_t)a;
  return (v > 255u) ? 255u : (uint8_t)v;
}

static void upload_jpeg_texture(uint16_t tex_id, const uint8_t *jpeg, uint32_t jpeg_len,
                                const uint8_t *alpha, uint32_t alpha_len) {
  if (!g_rd.wic || !jpeg || jpeg_len == 0) return;
  IWICStream *stream = NULL;
  IWICBitmapDecoder *dec = NULL;
  IWICBitmapFrameDecode *frame = NULL;
  IWICFormatConverter *conv = NULL;

  if (FAILED(IWICImagingFactory_CreateStream(g_rd.wic, &stream))) goto cleanup;
  if (FAILED(IWICStream_InitializeFromMemory(stream, (BYTE *)jpeg, jpeg_len))) goto cleanup;
  if (FAILED(IWICImagingFactory_CreateDecoderFromStream(g_rd.wic, (IStream *)stream, NULL,
                                                        WICDecodeMetadataCacheOnDemand, &dec))) goto cleanup;
  if (FAILED(IWICBitmapDecoder_GetFrame(dec, 0, &frame))) goto cleanup;
  if (FAILED(IWICImagingFactory_CreateFormatConverter(g_rd.wic, &conv))) goto cleanup;
  if (FAILED(IWICFormatConverter_Initialize(conv, (IWICBitmapSource *)frame,
                                            &kGUID_WICPixelFormat32bppRGBA,
                                            WICBitmapDitherTypeNone, NULL, 0.0,
                                            WICBitmapPaletteTypeCustom))) goto cleanup;
  UINT w = 0, h = 0;
  IWICFormatConverter_GetSize(conv, &w, &h);
  if (w > 0 && h > 0 && w <= 8192u && h <= 8192u && (uint64_t)w * (uint64_t)h <= 16777216ull) {
    size_t count = (size_t)w * (size_t)h;
    size_t sz = count * 4u;
    uint8_t *rgba = (uint8_t *)malloc(sz);
    if (rgba) {
      if (SUCCEEDED(IWICFormatConverter_CopyPixels(conv, NULL, w * 4u, (UINT)sz, rgba))) {
        if (alpha && alpha_len > 0u) {
          for (size_t i = 0; i < count; i++) {
            uint8_t a = (i < (size_t)alpha_len) ? alpha[i] : 0u;
            size_t p = i * 4u;
            rgba[p + 0u] = cf_unpremul_u8(rgba[p + 0u], a);
            rgba[p + 1u] = cf_unpremul_u8(rgba[p + 1u], a);
            rgba[p + 2u] = cf_unpremul_u8(rgba[p + 2u], a);
            rgba[p + 3u] = a;
          }
        }
        upload_rgba_texture(tex_id, w, h, rgba);
      }
      free(rgba);
    }
  }
cleanup:
  SAFE_RELEASE(IWICFormatConverter, conv);
  SAFE_RELEASE(IWICBitmapFrameDecode, frame);
  SAFE_RELEASE(IWICBitmapDecoder, dec);
  SAFE_RELEASE(IWICStream, stream);
}

static ID3D11Buffer *create_immutable_vb(const void *data, size_t byte_len) {
  if (!data || byte_len == 0) return NULL;
  D3D11_BUFFER_DESC bd;
  memset(&bd, 0, sizeof(bd));
  bd.ByteWidth = (UINT)byte_len;
  bd.Usage = D3D11_USAGE_IMMUTABLE;
  bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
  D3D11_SUBRESOURCE_DATA init;
  memset(&init, 0, sizeof(init));
  init.pSysMem = data;
  ID3D11Buffer *vb = NULL;
  ID3D11Device_CreateBuffer(g_rd.device, &bd, &init, &vb);
  return vb;
}

static void upload_dynamic_vb(ID3D11Buffer **vb_inout, uint32_t *cap_inout, bool *dyn_inout,
                              const void *data, size_t byte_len) {
  if (!data || byte_len == 0u) return;
  if (!*vb_inout || !*dyn_inout || (size_t)(*cap_inout) < byte_len) {
    SAFE_RELEASE(ID3D11Buffer, *vb_inout);
    size_t alloc_bytes = byte_len;
    if (alloc_bytes < 4096u) alloc_bytes = 4096u;
    if (*cap_inout > 0u && alloc_bytes < (size_t)(*cap_inout) * 2u) {
      alloc_bytes = (size_t)(*cap_inout) * 2u;
    }
    D3D11_BUFFER_DESC bd;
    memset(&bd, 0, sizeof(bd));
    bd.ByteWidth = (UINT)alloc_bytes;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(ID3D11Device_CreateBuffer(g_rd.device, &bd, NULL, vb_inout))) {
      *cap_inout = 0u;
      *dyn_inout = false;
      return;
    }
    *cap_inout = (uint32_t)alloc_bytes;
    *dyn_inout = true;
  }
  D3D11_MAPPED_SUBRESOURCE m;
  if (SUCCEEDED(ID3D11DeviceContext_Map(g_rd.ctx, (ID3D11Resource *)(*vb_inout), 0,
                                        D3D11_MAP_WRITE_DISCARD, 0, &m))) {
    memcpy(m.pData, data, byte_len);
    ID3D11DeviceContext_Unmap(g_rd.ctx, (ID3D11Resource *)(*vb_inout), 0);
  }
}

static void update_cb(const FlashDrawCB *cb) {
  D3D11_MAPPED_SUBRESOURCE m;
  if (SUCCEEDED(ID3D11DeviceContext_Map(g_rd.ctx, (ID3D11Resource *)g_rd.draw_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
    memcpy(m.pData, cb, sizeof(*cb));
    ID3D11DeviceContext_Unmap(g_rd.ctx, (ID3D11Resource *)g_rd.draw_cb, 0);
  }
}

static void update_filter_cb(const FlashFilterCB *cb) {
  D3D11_MAPPED_SUBRESOURCE m;
  if (SUCCEEDED(ID3D11DeviceContext_Map(g_rd.ctx, (ID3D11Resource *)g_rd.filter_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
    memcpy(m.pData, cb, sizeof(*cb));
    ID3D11DeviceContext_Unmap(g_rd.ctx, (ID3D11Resource *)g_rd.filter_cb, 0);
  }
}

/* ---- GPU Filter Post-Process Execution ---- */

typedef struct {
  uint8_t  kind;
  float    color[4];
  float    blur_x;
  float    blur_y;
  float    strength;
  float    distance;
  float    angle_rad;
  uint8_t  passes;
  uint8_t  flags;
  float    matrix[20];
  /* FILTER_CONVOLUTION (5) */
  uint8_t  conv_mx;
  uint8_t  conv_my;
  float    conv_divisor;
  float    conv_bias;
  float    conv_mat[25];
  /* FILTER_DISPLACEMENT (6) */
  uint16_t disp_tex_id;
  uint8_t  disp_comp_x;
  uint8_t  disp_comp_y;
  float    disp_scale_x;
  float    disp_scale_y;
  uint8_t  disp_mode;
  float    disp_map_x;
  float    disp_map_y;
  /* FILTER_GRADIENT_GLOW (7) / FILTER_GRADIENT_BEVEL (8) */
  uint8_t  grad_stop_count;
  float    grad_ratios[8];
  float    grad_colors[8][4];
} CfFilterSpec;

typedef struct {
  uint8_t saved_blend;
  uint8_t composite_blend;
  uint8_t entry_clip_lvl;
  bool    captured_blend;
  bool    has_drawn;
  bool    has_dirty;
  float   dirty_x0;
  float   dirty_y0;
  float   dirty_x1;
  float   dirty_y1;
} CfFilterStackFrame;

/* Flash BlurFilter(r) runs 1D box blurs of width r (sigma = sqrt((r^2 - 1) / 12), r <= 1 is identity).
 * Match that sigma with our 9-tap Gaussian kernel (sigma_kernel = 1.689 taps). */
static float flash_blur_step_px(float r) {
  return (r > 1.01f) ? (sqrtf((r * r - 1.0f) / 12.0f) / 1.689f) : 0.0f;
}

static void filt_union_dirty(CfFilterStackFrame *fr, float x0, float y0, float x1, float y1) {
  if (!fr->has_dirty) {
    fr->dirty_x0 = x0; fr->dirty_y0 = y0;
    fr->dirty_x1 = x1; fr->dirty_y1 = y1;
    fr->has_dirty = true;
  } else {
    if (x0 < fr->dirty_x0) fr->dirty_x0 = x0;
    if (y0 < fr->dirty_y0) fr->dirty_y0 = y0;
    if (x1 > fr->dirty_x1) fr->dirty_x1 = x1;
    if (y1 > fr->dirty_y1) fr->dirty_y1 = y1;
  }
}

static D3D11_RECT clamp_filter_rect(float x0, float y0, float x1, float y1) {
  LONG w = (LONG)g_rd.width;
  LONG h = (LONG)g_rd.height;
  float fw = (float)w;
  float fh = (float)h;
  if (!(x0 == x0) || !(y0 == y0) || !(x1 == x1) || !(y1 == y1)) {
    D3D11_RECT empty = { 0, 0, 0, 0 };
    return empty;
  }
  if (x0 < 0.0f) x0 = 0.0f; else if (x0 > fw) x0 = fw;
  if (y0 < 0.0f) y0 = 0.0f; else if (y0 > fh) y0 = fh;
  if (x1 < 0.0f) x1 = 0.0f; else if (x1 > fw) x1 = fw;
  if (y1 < 0.0f) y1 = 0.0f; else if (y1 > fh) y1 = fh;
  LONG lx0 = (LONG)floorf(x0);
  LONG ly0 = (LONG)floorf(y0);
  LONG lx1 = (LONG)ceilf(x1);
  LONG ly1 = (LONG)ceilf(y1);
  if (lx0 < 0) lx0 = 0;
  if (ly0 < 0) ly0 = 0;
  if (lx1 > w) lx1 = w;
  if (ly1 > h) ly1 = h;
  if (lx1 < lx0) lx1 = lx0;
  if (ly1 < ly0) ly1 = ly0;
  D3D11_RECT rc = { lx0, ly0, lx1, ly1 };
  return rc;
}

static void fill_filter_rect_cb(FlashFilterCB *fcb, const D3D11_RECT *rc, float inv_w, float inv_h) {
  fcb->rect_uv[0] = (float)rc->left   * inv_w;
  fcb->rect_uv[1] = (float)rc->top    * inv_h;
  fcb->rect_uv[2] = (float)rc->right  * inv_w;
  fcb->rect_uv[3] = (float)rc->bottom * inv_h;
  /* Strict inner texel center bounds so bilinear sampling never touches stale pixels outside rc */
  fcb->uv_bounds[0] = (rc->left   > 0)                 ? (((float)rc->left   + 0.51f) * inv_w) : -1.0f;
  fcb->uv_bounds[1] = (rc->top    > 0)                 ? (((float)rc->top    + 0.51f) * inv_h) : -1.0f;
  fcb->uv_bounds[2] = (rc->right  < (LONG)g_rd.width)  ? (((float)rc->right  - 0.51f) * inv_w) :  2.0f;
  fcb->uv_bounds[3] = (rc->bottom < (LONG)g_rd.height) ? (((float)rc->bottom - 0.51f) * inv_h) :  2.0f;
}

static void run_blur_pass(int src_idx, int dst_idx, float step_x, float step_y, float radius,
                          const D3D11_RECT *rc, float inv_w, float inv_h) {
  ID3D11ShaderResourceView *null_srvs[3] = { NULL, NULL, NULL };
  ID3D11DeviceContext_PSSetShaderResources(g_rd.ctx, 0, 3, null_srvs);
  ID3D11DeviceContext_OMSetRenderTargets(g_rd.ctx, 1, &g_rd.filt_pp_rtv[dst_idx], NULL);

  FlashFilterCB fcb;
  memset(&fcb, 0, sizeof(fcb));
  fcb.texel[0] = step_x;
  fcb.texel[1] = step_y;
  fcb.texel[2] = radius;
  fcb.texel[3] = 1.0f;
  fill_filter_rect_cb(&fcb, rc, inv_w, inv_h);
  update_filter_cb(&fcb);

  ID3D11DeviceContext_PSSetShader(g_rd.ctx, g_rd.ps_filt_blur, NULL, 0);
  ID3D11DeviceContext_PSSetShaderResources(g_rd.ctx, 0, 1, &g_rd.filt_pp_srv[src_idx]);
  ID3D11DeviceContext_Draw(g_rd.ctx, 6u, 0);
}

static void execute_filter_chain(
    uint32_t lvl, ID3D11RenderTargetView *parent_rtv, uint8_t composite_blend,
    uint8_t entry_clip_lvl, const D3D11_RECT *dirty_rc, const D3D11_RECT *out_rc,
    const CfFilterSpec *specs, uint32_t spec_count,
    float stage_min_x, float stage_min_y, float vp_x, float vp_y, float scale) {
  const float zero_blend[4] = { 0, 0, 0, 0 };
  ID3D11ShaderResourceView *null_srvs[3] = { NULL, NULL, NULL };
  float inv_w = 1.0f / (float)g_rd.width;
  float inv_h = 1.0f / (float)g_rd.height;

  D3D11_VIEWPORT full_vp = { 0.0f, 0.0f, (float)g_rd.width, (float)g_rd.height, 0.0f, 1.0f };
  ID3D11DeviceContext_RSSetViewports(g_rd.ctx, 1, &full_vp);
  ID3D11DeviceContext_RSSetState(g_rd.ctx, g_rd.rs_nocull_scissor);
  ID3D11DeviceContext_IASetInputLayout(g_rd.ctx, NULL);
  ID3D11DeviceContext_IASetPrimitiveTopology(g_rd.ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  ID3D11DeviceContext_VSSetShader(g_rd.ctx, g_rd.vs_filt_rect, NULL, 0);
  ID3D11DeviceContext_VSSetConstantBuffers(g_rd.ctx, 1, 1, &g_rd.filter_cb);
  ID3D11DeviceContext_PSSetConstantBuffers(g_rd.ctx, 1, 1, &g_rd.filter_cb);
  ID3D11DeviceContext_PSSetSamplers(g_rd.ctx, 1, 1, &g_rd.samp_clamp);
  ID3D11DeviceContext_OMSetDepthStencilState(g_rd.ctx, g_rd.ds_disabled, 0u);
  ID3D11DeviceContext_OMSetBlendState(g_rd.ctx, g_rd.bs_opaque, zero_blend, 0xFFFFFFFFu);

  bool out_valid = (out_rc->right > out_rc->left) && (out_rc->bottom > out_rc->top);
  bool dirty_valid = (dirty_rc->right > dirty_rc->left) && (dirty_rc->bottom > dirty_rc->top);

  /* 1. Scissored MSAA resolve: filt_msaa_srv[lvl] -> filt_pp_rtv[0] ONLY over out_rc! */
  if (out_valid) {
    ID3D11DeviceContext_PSSetShaderResources(g_rd.ctx, 0, 3, null_srvs);
    ID3D11DeviceContext_OMSetRenderTargets(g_rd.ctx, 1, &g_rd.filt_pp_rtv[0], NULL);
    ID3D11DeviceContext_RSSetScissorRects(g_rd.ctx, 1, out_rc);

    FlashFilterCB rcb;
    memset(&rcb, 0, sizeof(rcb));
    rcb.texel[3] = (float)g_rd.msaa_samples;
    fill_filter_rect_cb(&rcb, out_rc, inv_w, inv_h);
    update_filter_cb(&rcb);

    if (g_rd.msaa_samples > 1) {
      ID3D11DeviceContext_PSSetShader(g_rd.ctx, g_rd.ps_filt_resolve_ms, NULL, 0);
      ID3D11DeviceContext_PSSetShaderResources(g_rd.ctx, 2, 1, &g_rd.filt_msaa_srv[lvl]);
    } else {
      ID3D11DeviceContext_PSSetShader(g_rd.ctx, g_rd.ps_filt_resolve_1x, NULL, 0);
      ID3D11DeviceContext_PSSetShaderResources(g_rd.ctx, 0, 1, &g_rd.filt_msaa_srv[lvl]);
    }
    ID3D11DeviceContext_Draw(g_rd.ctx, 6u, 0);
  }

  /* 2. Immediately clear ONLY dirty_rc on filt_msaa_rtv[lvl] so it is 100% transparent for next use! */
  if (dirty_valid) {
    ID3D11DeviceContext_PSSetShaderResources(g_rd.ctx, 0, 3, null_srvs);
    ID3D11DeviceContext_OMSetRenderTargets(g_rd.ctx, 1, &g_rd.filt_msaa_rtv[lvl], NULL);
    ID3D11DeviceContext_RSSetScissorRects(g_rd.ctx, 1, dirty_rc);

    FlashFilterCB ccb;
    memset(&ccb, 0, sizeof(ccb));
    fill_filter_rect_cb(&ccb, dirty_rc, inv_w, inv_h);
    update_filter_cb(&ccb);

    ID3D11DeviceContext_PSSetShader(g_rd.ctx, g_rd.ps_filt_clear, NULL, 0);
    ID3D11DeviceContext_Draw(g_rd.ctx, 6u, 0);
  }

  if (!out_valid) {
    ID3D11DeviceContext_PSSetShaderResources(g_rd.ctx, 0, 3, null_srvs);
    return;
  }

  ID3D11DeviceContext_RSSetScissorRects(g_rd.ctx, 1, out_rc);
  int cur = 0;

  for (uint32_t fi = 0; fi < spec_count; fi++) {
    const CfFilterSpec *sp = &specs[fi];
    int tmpA = (cur + 1) % 3;
    int tmpB = (cur + 2) % 3;
    uint32_t passes = sp->passes;
    if (passes < 1u) passes = 1u;
    if (passes > 3u) passes = 3u;

    if (sp->kind == 1u) { /* FILTER_BLUR */
      float rx = sp->blur_x * scale;
      float ry = sp->blur_y * scale;
      float step_px_x = flash_blur_step_px(rx);
      float step_px_y = flash_blur_step_px(ry);
      float sx = step_px_x * inv_w;
      float sy = step_px_y * inv_h;
      if (step_px_x > 0.0f || step_px_y > 0.0f) {
        int dst_slot = tmpA;
        for (uint32_t p = 0; p < passes; p++) {
          if (step_px_x > 0.0f) {
            run_blur_pass(cur, dst_slot, sx, 0.0f, rx, out_rc, inv_w, inv_h);
            int sw = cur; cur = dst_slot; dst_slot = sw;
          }
          if (step_px_y > 0.0f) {
            run_blur_pass(cur, dst_slot, 0.0f, sy, ry, out_rc, inv_w, inv_h);
            int sw = cur; cur = dst_slot; dst_slot = sw;
          }
        }
      }
    } else if (sp->kind == 0u || sp->kind == 2u || sp->kind == 3u) { /* DROPSHADOW / GLOW / BEVEL */
      float rx = sp->blur_x * scale;
      float ry = sp->blur_y * scale;
      float step_px_x = flash_blur_step_px(rx);
      float step_px_y = flash_blur_step_px(ry);
      float sx = step_px_x * inv_w;
      float sy = step_px_y * inv_h;
      int blur_src = cur;
      if (step_px_x > 0.0f || step_px_y > 0.0f) {
        int scratch_dst = tmpA;
        int scratch_alt = tmpB;
        for (uint32_t p = 0; p < passes; p++) {
          if (step_px_x > 0.0f) {
            run_blur_pass(blur_src, scratch_dst, sx, 0.0f, rx, out_rc, inv_w, inv_h);
            blur_src = scratch_dst;
            int sw = scratch_dst; scratch_dst = scratch_alt; scratch_alt = sw;
          }
          if (step_px_y > 0.0f) {
            run_blur_pass(blur_src, scratch_dst, 0.0f, sy, ry, out_rc, inv_w, inv_h);
            blur_src = scratch_dst;
            int sw = scratch_dst; scratch_dst = scratch_alt; scratch_alt = sw;
          }
        }
      }
      int comp_dst = (blur_src == tmpA) ? tmpB : tmpA;

      /* Composite shifted/blurred silhouette with original sharp source `cur` -> `comp_dst` */
      ID3D11DeviceContext_PSSetShaderResources(g_rd.ctx, 0, 3, null_srvs);
      ID3D11DeviceContext_OMSetRenderTargets(g_rd.ctx, 1, &g_rd.filt_pp_rtv[comp_dst], NULL);

      FlashFilterCB fcb;
      memset(&fcb, 0, sizeof(fcb));
      fcb.texel[3] = sp->strength;
      memcpy(fcb.color, sp->color, sizeof(sp->color));
      float dist = (sp->kind == 2u) ? 0.0f : (sp->distance * scale);
      fcb.offset[0] = cosf(sp->angle_rad) * dist * inv_w;
      fcb.offset[1] = sinf(sp->angle_rad) * dist * inv_h;
      fcb.offset[2] = (float)sp->flags;
      fcb.offset[3] = (float)sp->kind;
      fill_filter_rect_cb(&fcb, out_rc, inv_w, inv_h);
      update_filter_cb(&fcb);

      ID3D11ShaderResourceView *pair[2] = { g_rd.filt_pp_srv[cur], g_rd.filt_pp_srv[blur_src] };
      ID3D11DeviceContext_PSSetShader(g_rd.ctx, g_rd.ps_filt_glow, NULL, 0);
      ID3D11DeviceContext_PSSetShaderResources(g_rd.ctx, 0, 2, pair);
      ID3D11DeviceContext_Draw(g_rd.ctx, 6u, 0);
      cur = comp_dst;
    } else if (sp->kind == 4u) { /* FILTER_COLORMATRIX */
      ID3D11DeviceContext_PSSetShaderResources(g_rd.ctx, 0, 3, null_srvs);
      ID3D11DeviceContext_OMSetRenderTargets(g_rd.ctx, 1, &g_rd.filt_pp_rtv[tmpA], NULL);

      FlashFilterCB fcb;
      memset(&fcb, 0, sizeof(fcb));
      fcb.cm_row0[0] = sp->matrix[0];  fcb.cm_row0[1] = sp->matrix[1];  fcb.cm_row0[2] = sp->matrix[2];  fcb.cm_row0[3] = sp->matrix[3];
      fcb.cm_row1[0] = sp->matrix[5];  fcb.cm_row1[1] = sp->matrix[6];  fcb.cm_row1[2] = sp->matrix[7];  fcb.cm_row1[3] = sp->matrix[8];
      fcb.cm_row2[0] = sp->matrix[10]; fcb.cm_row2[1] = sp->matrix[11]; fcb.cm_row2[2] = sp->matrix[12]; fcb.cm_row2[3] = sp->matrix[13];
      fcb.cm_row3[0] = sp->matrix[15]; fcb.cm_row3[1] = sp->matrix[16]; fcb.cm_row3[2] = sp->matrix[17]; fcb.cm_row3[3] = sp->matrix[18];
      fcb.cm_off[0]  = sp->matrix[4]  / 255.0f;
      fcb.cm_off[1]  = sp->matrix[9]  / 255.0f;
      fcb.cm_off[2]  = sp->matrix[14] / 255.0f;
      fcb.cm_off[3]  = sp->matrix[19] / 255.0f;
      fill_filter_rect_cb(&fcb, out_rc, inv_w, inv_h);
      update_filter_cb(&fcb);

      ID3D11DeviceContext_PSSetShader(g_rd.ctx, g_rd.ps_filt_cmat, NULL, 0);
      ID3D11DeviceContext_PSSetShaderResources(g_rd.ctx, 0, 1, &g_rd.filt_pp_srv[cur]);
      ID3D11DeviceContext_Draw(g_rd.ctx, 6u, 0);
      cur = tmpA;
    } else if (sp->kind == 5u) { /* FILTER_CONVOLUTION (up to 5x5) */
      ID3D11DeviceContext_PSSetShaderResources(g_rd.ctx, 0, 3, null_srvs);
      ID3D11DeviceContext_OMSetRenderTargets(g_rd.ctx, 1, &g_rd.filt_pp_rtv[tmpA], NULL);

      FlashFilterCB fcb;
      memset(&fcb, 0, sizeof(fcb));
      uint8_t mx = (sp->conv_mx >= 1u && sp->conv_mx <= 5u) ? sp->conv_mx : 1u;
      uint8_t my = (sp->conv_my >= 1u && sp->conv_my <= 5u) ? sp->conv_my : 1u;
      float inv_div = (fabsf(sp->conv_divisor) > 1e-6f) ? (1.0f / sp->conv_divisor) : 1.0f;
      fcb.texel[0] = inv_w;
      fcb.texel[1] = inv_h;
      memcpy(fcb.color, sp->color, sizeof(sp->color));
      fcb.offset[2] = (float)sp->flags;
      fcb.offset[3] = (float)sp->kind;
      fcb.extra0[0] = (float)mx;
      fcb.extra0[1] = (float)my;
      fcb.extra0[2] = inv_div;
      fcb.extra0[3] = sp->conv_bias / 255.0f;
      uint32_t total = (uint32_t)mx * (uint32_t)my;
      if (total > 25u) total = 25u;
      for (uint32_t k = 0u; k < total; k++) {
        fcb.conv_w[k >> 2][k & 3u] = sp->conv_mat[k];
      }
      fill_filter_rect_cb(&fcb, out_rc, inv_w, inv_h);
      update_filter_cb(&fcb);

      ID3D11DeviceContext_PSSetShader(g_rd.ctx, g_rd.ps_filt_conv, NULL, 0);
      ID3D11DeviceContext_PSSetShaderResources(g_rd.ctx, 0, 1, &g_rd.filt_pp_srv[cur]);
      ID3D11DeviceContext_Draw(g_rd.ctx, 6u, 0);
      cur = tmpA;
    } else if (sp->kind == 6u) { /* FILTER_DISPLACEMENT */
      GpuTexture *mt = g_rd.textures[sp->disp_tex_id];
      if (mt && mt->srv && mt->width > 0u && mt->height > 0u) {
        ID3D11DeviceContext_PSSetShaderResources(g_rd.ctx, 0, 3, null_srvs);
        ID3D11DeviceContext_OMSetRenderTargets(g_rd.ctx, 1, &g_rd.filt_pp_rtv[tmpA], NULL);

        FlashFilterCB fcb;
        memset(&fcb, 0, sizeof(fcb));
        memcpy(fcb.color, sp->color, sizeof(sp->color));
        fcb.extra0[0] = sp->disp_map_x;
        fcb.extra0[1] = sp->disp_map_y;
        fcb.extra0[2] = 1.0f / (float)mt->width;
        fcb.extra0[3] = 1.0f / (float)mt->height;
        fcb.extra1[0] = sp->disp_scale_x * scale * inv_w;
        fcb.extra1[1] = sp->disp_scale_y * scale * inv_h;
        fcb.extra1[2] = (float)sp->disp_comp_x;
        fcb.extra1[3] = (float)sp->disp_comp_y;
        fcb.extra2[0] = vp_x;
        fcb.extra2[1] = vp_y;
        fcb.extra2[2] = (scale > 1e-5f) ? (1.0f / scale) : 1.0f;
        fcb.extra2[3] = (float)sp->disp_mode;
        fcb.extra3[0] = (float)g_rd.width;
        fcb.extra3[1] = (float)g_rd.height;
        fcb.extra3[2] = stage_min_x;
        fcb.extra3[3] = stage_min_y;
        fill_filter_rect_cb(&fcb, out_rc, inv_w, inv_h);
        update_filter_cb(&fcb);

        ID3D11ShaderResourceView *pair[2] = { g_rd.filt_pp_srv[cur], mt->srv };
        ID3D11DeviceContext_PSSetShader(g_rd.ctx, g_rd.ps_filt_disp, NULL, 0);
        ID3D11DeviceContext_PSSetShaderResources(g_rd.ctx, 0, 2, pair);
        ID3D11DeviceContext_Draw(g_rd.ctx, 6u, 0);
        cur = tmpA;
      }
    } else if (sp->kind == 7u || sp->kind == 8u) { /* FILTER_GRADIENT_GLOW / FILTER_GRADIENT_BEVEL */
      float rx = sp->blur_x * scale;
      float ry = sp->blur_y * scale;
      float step_px_x = flash_blur_step_px(rx);
      float step_px_y = flash_blur_step_px(ry);
      float sx = step_px_x * inv_w;
      float sy = step_px_y * inv_h;
      int blur_src = cur;
      if (step_px_x > 0.0f || step_px_y > 0.0f) {
        int scratch_dst = tmpA;
        int scratch_alt = tmpB;
        for (uint32_t p = 0; p < passes; p++) {
          if (step_px_x > 0.0f) {
            run_blur_pass(blur_src, scratch_dst, sx, 0.0f, rx, out_rc, inv_w, inv_h);
            blur_src = scratch_dst;
            int sw = scratch_dst; scratch_dst = scratch_alt; scratch_alt = sw;
          }
          if (step_px_y > 0.0f) {
            run_blur_pass(blur_src, scratch_dst, 0.0f, sy, ry, out_rc, inv_w, inv_h);
            blur_src = scratch_dst;
            int sw = scratch_dst; scratch_dst = scratch_alt; scratch_alt = sw;
          }
        }
      }
      int comp_dst = (blur_src == tmpA) ? tmpB : tmpA;

      ID3D11DeviceContext_PSSetShaderResources(g_rd.ctx, 0, 3, null_srvs);
      ID3D11DeviceContext_OMSetRenderTargets(g_rd.ctx, 1, &g_rd.filt_pp_rtv[comp_dst], NULL);

      FlashFilterCB fcb;
      memset(&fcb, 0, sizeof(fcb));
      fcb.texel[3] = sp->strength;
      memcpy(fcb.color, sp->color, sizeof(sp->color));
      float dist = sp->distance * scale;
      fcb.offset[0] = cosf(sp->angle_rad) * dist * inv_w;
      fcb.offset[1] = sinf(sp->angle_rad) * dist * inv_h;
      fcb.offset[2] = (float)sp->flags;
      fcb.offset[3] = (float)sp->kind;
      uint8_t sc = (sp->grad_stop_count <= 8u) ? sp->grad_stop_count : 8u;
      fcb.extra0[0] = (float)sc;
      for (uint8_t si = 0u; si < sc; si++) {
        memcpy(fcb.fgrad_colors[si], sp->grad_colors[si], 16u);
        fcb.fgrad_ratios[si >> 2][si & 3u] = sp->grad_ratios[si];
      }
      fill_filter_rect_cb(&fcb, out_rc, inv_w, inv_h);
      update_filter_cb(&fcb);

      ID3D11ShaderResourceView *pair[2] = { g_rd.filt_pp_srv[cur], g_rd.filt_pp_srv[blur_src] };
      ID3D11DeviceContext_PSSetShader(g_rd.ctx, g_rd.ps_filt_grad, NULL, 0);
      ID3D11DeviceContext_PSSetShaderResources(g_rd.ctx, 0, 2, pair);
      ID3D11DeviceContext_Draw(g_rd.ctx, 6u, 0);
      cur = comp_dst;
    }
  }

  /* Composite final filtered texture back onto parent RT using active BlendMode & parent stencil clip! */
  ID3D11DeviceContext_PSSetShaderResources(g_rd.ctx, 0, 3, null_srvs);
  if (entry_clip_lvl > 0u) {
    ID3D11DeviceContext_OMSetRenderTargets(g_rd.ctx, 1, &parent_rtv, g_rd.msaa_dsv);
    ID3D11DeviceContext_OMSetDepthStencilState(g_rd.ctx, g_rd.ds_stroke, (UINT)(entry_clip_lvl << 1));
  } else {
    ID3D11DeviceContext_OMSetRenderTargets(g_rd.ctx, 1, &parent_rtv, NULL);
    ID3D11DeviceContext_OMSetDepthStencilState(g_rd.ctx, g_rd.ds_disabled, 0u);
  }
  FlashFilterCB comp_cb;
  memset(&comp_cb, 0, sizeof(comp_cb));
  fill_filter_rect_cb(&comp_cb, out_rc, inv_w, inv_h);
  update_filter_cb(&comp_cb);

  ID3D11DeviceContext_OMSetBlendState(g_rd.ctx, get_flash_blend_state(composite_blend), zero_blend, 0xFFFFFFFFu);
  ID3D11DeviceContext_PSSetShader(g_rd.ctx, g_rd.ps_filt_comp, NULL, 0);
  ID3D11DeviceContext_PSSetShaderResources(g_rd.ctx, 0, 1, &g_rd.filt_pp_srv[cur]);
  ID3D11DeviceContext_Draw(g_rd.ctx, 6u, 0);

  ID3D11DeviceContext_PSSetShaderResources(g_rd.ctx, 0, 3, null_srvs);
}

/* ---- Live Stage3D / AGAL HLSL 5.0 Execution (`CF3D` v1) ---- */

static D3D11_COMPARISON_FUNC s3d_cmp_to_d3d(uint8_t cmp) {
  switch (cmp) {
    case 0u: return D3D11_COMPARISON_ALWAYS;
    case 1u: return D3D11_COMPARISON_EQUAL;
    case 2u: return D3D11_COMPARISON_GREATER;
    case 3u: return D3D11_COMPARISON_GREATER_EQUAL;
    case 4u: return D3D11_COMPARISON_LESS;
    case 5u: return D3D11_COMPARISON_LESS_EQUAL;
    case 6u: return D3D11_COMPARISON_NEVER;
    case 7u: return D3D11_COMPARISON_NOT_EQUAL;
    default: return D3D11_COMPARISON_LESS;
  }
}

static D3D11_BLEND s3d_blend_to_d3d(uint8_t b) {
  switch (b) {
    case 0u: return D3D11_BLEND_ONE;
    case 1u: return D3D11_BLEND_ZERO;
    case 2u: return D3D11_BLEND_SRC_ALPHA;
    case 3u: return D3D11_BLEND_SRC_COLOR;
    case 4u: return D3D11_BLEND_DEST_ALPHA;
    case 5u: return D3D11_BLEND_DEST_COLOR;
    case 6u: return D3D11_BLEND_INV_SRC_ALPHA;
    case 7u: return D3D11_BLEND_INV_SRC_COLOR;
    case 8u: return D3D11_BLEND_INV_DEST_ALPHA;
    case 9u: return D3D11_BLEND_INV_DEST_COLOR;
    default: return D3D11_BLEND_ONE;
  }
}

static DXGI_FORMAT s3d_vbfmt_to_dxgi(uint8_t fmt) {
  switch (fmt) {
    case 0u: return DXGI_FORMAT_R32_FLOAT;
    case 1u: return DXGI_FORMAT_R32G32_FLOAT;
    case 2u: return DXGI_FORMAT_R32G32B32_FLOAT;
    case 3u: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case 4u: return DXGI_FORMAT_R8G8B8A8_UNORM;
    default: return DXGI_FORMAT_R32G32B32A32_FLOAT;
  }
}

static bool ensure_s3d_cbs(void) {
  if (!g_rd.s3d_vs_cb) {
    D3D11_BUFFER_DESC cbd;
    memset(&cbd, 0, sizeof(cbd));
    cbd.ByteWidth = 256u * 16u; /* covers AGAL v1 vc[128] and v2 vc[250] */
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(ID3D11Device_CreateBuffer(g_rd.device, &cbd, NULL, &g_rd.s3d_vs_cb))) return false;
  }
  if (!g_rd.s3d_fs_cb) {
    D3D11_BUFFER_DESC cbd;
    memset(&cbd, 0, sizeof(cbd));
    cbd.ByteWidth = 64u * 16u; /* covers AGAL v1 fc[28] and v2 fc[64] */
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(ID3D11Device_CreateBuffer(g_rd.device, &cbd, NULL, &g_rd.s3d_fs_cb))) return false;
  }
  return true;
}

static ID3D11RasterizerState *get_s3d_rs(uint8_t cull, bool scissor) {
  uint8_t ci = (cull <= 2u) ? cull : 0u;
  uint8_t si = scissor ? 1u : 0u;
  if (!g_rd.s3d_rs[ci][si]) {
    D3D11_RASTERIZER_DESC d;
    memset(&d, 0, sizeof(d));
    d.FillMode = D3D11_FILL_SOLID;
    d.CullMode = (ci == 1u) ? D3D11_CULL_BACK : (ci == 2u) ? D3D11_CULL_FRONT : D3D11_CULL_NONE;
    d.FrontCounterClockwise = FALSE;
    d.DepthClipEnable = TRUE;
    d.ScissorEnable = scissor ? TRUE : FALSE;
    d.MultisampleEnable = (g_rd.msaa_samples > 1) ? TRUE : FALSE;
    ID3D11Device_CreateRasterizerState(g_rd.device, &d, &g_rd.s3d_rs[ci][si]);
  }
  return g_rd.s3d_rs[ci][si];
}

static ID3D11DepthStencilState *get_s3d_ds(uint8_t cmp, bool mask) {
  uint8_t ci = (cmp < 8u) ? cmp : 4u;
  uint8_t mi = mask ? 1u : 0u;
  if (!g_rd.s3d_ds[ci][mi]) {
    D3D11_DEPTH_STENCIL_DESC d;
    memset(&d, 0, sizeof(d));
    d.DepthEnable = TRUE;
    d.DepthWriteMask = mask ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
    d.DepthFunc = s3d_cmp_to_d3d(ci);
    d.StencilEnable = FALSE;
    ID3D11Device_CreateDepthStencilState(g_rd.device, &d, &g_rd.s3d_ds[ci][mi]);
  }
  return g_rd.s3d_ds[ci][mi];
}

static ID3D11BlendState *get_s3d_bs(uint8_t src, uint8_t dst) {
  uint8_t si = (src < 10u) ? src : 0u;
  uint8_t di = (dst < 10u) ? dst : 1u;
  if (!g_rd.s3d_bs[si][di]) {
    D3D11_BLEND_DESC d;
    memset(&d, 0, sizeof(d));
    d.RenderTarget[0].BlendEnable = (si == 0u && di == 1u) ? FALSE : TRUE;
    d.RenderTarget[0].SrcBlend = s3d_blend_to_d3d(si);
    d.RenderTarget[0].DestBlend = s3d_blend_to_d3d(di);
    d.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    d.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    d.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    d.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    d.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ID3D11Device_CreateBlendState(g_rd.device, &d, &g_rd.s3d_bs[si][di]);
  }
  return g_rd.s3d_bs[si][di];
}

static void s3d_upload_vb(uint32_t handle, uint32_t num_verts, uint32_t data32_per_vert,
                          const uint8_t *data, size_t byte_len) {
  if (handle >= S3D_MAX_VBS || !data || byte_len == 0u) return;
  S3dGpuVB *vb = &g_rd.s3d_vbs[handle];
  if (!vb->buf || vb->cap_bytes < byte_len) {
    SAFE_RELEASE(ID3D11Buffer, vb->buf);
    D3D11_BUFFER_DESC bd;
    memset(&bd, 0, sizeof(bd));
    bd.ByteWidth = (UINT)byte_len;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(ID3D11Device_CreateBuffer(g_rd.device, &bd, NULL, &vb->buf))) {
      vb->cap_bytes = 0;
      return;
    }
    vb->cap_bytes = (uint32_t)byte_len;
  }
  D3D11_MAPPED_SUBRESOURCE m;
  if (SUCCEEDED(ID3D11DeviceContext_Map(g_rd.ctx, (ID3D11Resource *)vb->buf, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
    memcpy(m.pData, data, byte_len);
    ID3D11DeviceContext_Unmap(g_rd.ctx, (ID3D11Resource *)vb->buf, 0);
  }
  vb->num_verts = num_verts;
  vb->data32_per_vert = data32_per_vert;
}

static void s3d_upload_ib(uint32_t handle, uint32_t num_indices, const uint8_t *data, size_t byte_len) {
  if (handle >= S3D_MAX_IBS || !data || byte_len == 0u) return;
  S3dGpuIB *ib = &g_rd.s3d_ibs[handle];
  if (!ib->buf || ib->cap_bytes < byte_len) {
    SAFE_RELEASE(ID3D11Buffer, ib->buf);
    D3D11_BUFFER_DESC bd;
    memset(&bd, 0, sizeof(bd));
    bd.ByteWidth = (UINT)byte_len;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(ID3D11Device_CreateBuffer(g_rd.device, &bd, NULL, &ib->buf))) {
      ib->cap_bytes = 0;
      return;
    }
    ib->cap_bytes = (uint32_t)byte_len;
  }
  D3D11_MAPPED_SUBRESOURCE m;
  if (SUCCEEDED(ID3D11DeviceContext_Map(g_rd.ctx, (ID3D11Resource *)ib->buf, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
    memcpy(m.pData, data, byte_len);
    ID3D11DeviceContext_Unmap(g_rd.ctx, (ID3D11Resource *)ib->buf, 0);
  }
  ib->num_indices = num_indices;
}

static void s3d_upload_tex(uint32_t handle, uint32_t w, uint32_t h, uint8_t fmt,
                           const uint8_t *rgba, size_t byte_len) {
  if (handle >= S3D_MAX_TEXS || w == 0u || h == 0u || !rgba) return;
  if (byte_len < (size_t)w * (size_t)h * 4u) return;
  S3dGpuTex *gt = &g_rd.s3d_texs[handle];
  SAFE_RELEASE(ID3D11ShaderResourceView, gt->srv);
  SAFE_RELEASE(ID3D11Texture2D, gt->tex);

  D3D11_TEXTURE2D_DESC td;
  memset(&td, 0, sizeof(td));
  td.Width = w;
  td.Height = h;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = (fmt == 0u) ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_IMMUTABLE;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

  D3D11_SUBRESOURCE_DATA init;
  memset(&init, 0, sizeof(init));
  init.pSysMem = rgba;
  init.SysMemPitch = w * 4u;

  if (FAILED(ID3D11Device_CreateTexture2D(g_rd.device, &td, &init, &gt->tex))) return;
  if (FAILED(ID3D11Device_CreateShaderResourceView(g_rd.device, (ID3D11Resource *)gt->tex, NULL, &gt->srv))) {
    SAFE_RELEASE(ID3D11Texture2D, gt->tex);
    return;
  }
  gt->width = w;
  gt->height = h;
}

static void s3d_upload_prog(uint32_t handle, const char *vs_hlsl, size_t vs_len,
                            const char *fs_hlsl, size_t fs_len) {
  if (handle >= S3D_MAX_PROGS || !vs_hlsl || !fs_hlsl || vs_len == 0u || fs_len == 0u) return;
  CfD3DCompileFn cfn = ensure_s3d_compiler();
  if (!cfn) return;

  S3dGpuProg *pr = &g_rd.s3d_progs[handle];
  SAFE_RELEASE(ID3D11InputLayout, pr->cached_il);
  SAFE_RELEASE(ID3D10Blob, pr->vs_blob);
  SAFE_RELEASE(ID3D11VertexShader, pr->vs);
  SAFE_RELEASE(ID3D11PixelShader, pr->ps);
  pr->has_cached_il = false;

  ID3DBlob *vsb = compile_hlsl(cfn, vs_hlsl, vs_len, "agal_vs.hlsl", "vs_main", "vs_5_0", CF_D3DCOMPILE_OPT3);
  if (!vsb) return;
  ID3DBlob *fsb = compile_hlsl(cfn, fs_hlsl, fs_len, "agal_fs.hlsl", "ps_main", "ps_5_0", CF_D3DCOMPILE_OPT3);
  if (!fsb) {
    SAFE_RELEASE(ID3D10Blob, vsb);
    return;
  }

  HRESULT h1 = ID3D11Device_CreateVertexShader(
    g_rd.device, ID3D10Blob_GetBufferPointer(vsb), ID3D10Blob_GetBufferSize(vsb), NULL, &pr->vs);
  HRESULT h2 = ID3D11Device_CreatePixelShader(
    g_rd.device, ID3D10Blob_GetBufferPointer(fsb), ID3D10Blob_GetBufferSize(fsb), NULL, &pr->ps);
  SAFE_RELEASE(ID3D10Blob, fsb);

  if (FAILED(h1) || FAILED(h2) || !pr->vs || !pr->ps) {
    SAFE_RELEASE(ID3D11VertexShader, pr->vs);
    SAFE_RELEASE(ID3D11PixelShader, pr->ps);
    SAFE_RELEASE(ID3D10Blob, vsb);
    return;
  }
  pr->vs_blob = vsb;
}

static ID3D11InputLayout *s3d_get_input_layout(S3dGpuProg *pr, const S3dAttrBinding attrs[S3D_MAX_ATTRS]) {
  if (!pr || !pr->vs_blob) return NULL;
  if (pr->has_cached_il && pr->cached_il) {
    bool same = true;
    for (uint32_t i = 0; i < S3D_MAX_ATTRS; i++) {
      if (pr->cached_attrs[i].active != attrs[i].active ||
          pr->cached_attrs[i].format != attrs[i].format ||
          pr->cached_attrs[i].buffer_offset != attrs[i].buffer_offset) {
        same = false;
        break;
      }
    }
    if (same) return pr->cached_il;
  }

  SAFE_RELEASE(ID3D11InputLayout, pr->cached_il);
  pr->has_cached_il = false;

  D3D11_INPUT_ELEMENT_DESC elems[S3D_MAX_ATTRS];
  UINT n_elems = 0;
  for (uint32_t i = 0; i < S3D_MAX_ATTRS; i++) {
    if (attrs[i].active) {
      D3D11_INPUT_ELEMENT_DESC *e = &elems[n_elems++];
      memset(e, 0, sizeof(*e));
      e->SemanticName = "TEXCOORD";
      e->SemanticIndex = i;
      e->Format = s3d_vbfmt_to_dxgi(attrs[i].format);
      e->InputSlot = i;
      e->AlignedByteOffset = attrs[i].buffer_offset * 4u;
      e->InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
      e->InstanceDataStepRate = 0;
    }
  }
  if (n_elems == 0u) return NULL;

  if (SUCCEEDED(ID3D11Device_CreateInputLayout(
        g_rd.device, elems, n_elems,
        ID3D10Blob_GetBufferPointer(pr->vs_blob),
        ID3D10Blob_GetBufferSize(pr->vs_blob), &pr->cached_il))) {
    memcpy(pr->cached_attrs, attrs, sizeof(pr->cached_attrs));
    pr->has_cached_il = true;
    return pr->cached_il;
  }
  return NULL;
}

static void execute_stage3d_stream(
    const uint8_t *stream, size_t stream_len,
    ID3D11RenderTargetView *cur_rtv, const D3D11_VIEWPORT *vp, bool in_filter) {
  if (!stream || stream_len < 21u || !ensure_s3d_cbs()) return;

  BufRd sr = { stream, stream_len, 0 };
  uint32_t magic = rd_u32(&sr);
  if (magic != 0x44334643u) return; /* "CF3D" */
  (void)rd_u16(&sr); /* version */
  (void)rd_u16(&sr); /* flags */
  uint32_t bb_w = rd_u32(&sr);
  uint32_t bb_h = rd_u32(&sr);
  (void)rd_u32(&sr); /* antiAlias */
  uint8_t enable_depth = rd_u8(&sr);
  if (bb_w == 0u) bb_w = 800u;
  if (bb_h == 0u) bb_h = 500u;

  const float zero_blend[4] = { 0, 0, 0, 0 };
  ID3D11DeviceContext_OMSetRenderTargets(g_rd.ctx, 1, &cur_rtv, g_rd.msaa_dsv);
  ID3D11DeviceContext_RSSetViewports(g_rd.ctx, 1, vp);
  ID3D11DeviceContext_IASetPrimitiveTopology(g_rd.ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

  while (sr.pos < sr.len) {
    uint8_t op = rd_u8(&sr);
    if (op == 0xFFu) break; /* S3D_CMD_END */

    if (op == 1u) { /* S3D_CMD_UPLOAD_VB */
      uint32_t h = rd_u32(&sr);
      uint32_t nv = rd_u32(&sr);
      uint32_t d32 = rd_u32(&sr);
      uint32_t fcnt = rd_u32(&sr);
      size_t bytes = (size_t)fcnt * 4u;
      if (!rd_has(&sr, bytes)) break;
      s3d_upload_vb(h, nv, d32, sr.p + sr.pos, bytes);
      sr.pos += bytes;
    } else if (op == 2u) { /* S3D_CMD_UPLOAD_IB */
      uint32_t h = rd_u32(&sr);
      uint32_t nidx = rd_u32(&sr);
      size_t bytes = (size_t)nidx * 2u;
      if (!rd_has(&sr, bytes)) break;
      s3d_upload_ib(h, nidx, sr.p + sr.pos, bytes);
      sr.pos += bytes;
    } else if (op == 3u) { /* S3D_CMD_UPLOAD_TEX */
      uint32_t h = rd_u32(&sr);
      uint32_t tw = rd_u32(&sr);
      uint32_t th = rd_u32(&sr);
      uint8_t fmt = rd_u8(&sr);
      uint32_t blen = rd_u32(&sr);
      if (!rd_has(&sr, blen)) break;
      s3d_upload_tex(h, tw, th, fmt, sr.p + sr.pos, blen);
      sr.pos += blen;
    } else if (op == 4u) { /* S3D_CMD_UPLOAD_PROG */
      uint32_t h = rd_u32(&sr);
      (void)rd_u32(&sr); /* vsVersion */
      (void)rd_u32(&sr); /* fsVersion */
      uint32_t vsh_len = rd_u32(&sr);
      if (!rd_has(&sr, vsh_len)) break;
      const char *vsh = (const char *)(sr.p + sr.pos);
      sr.pos += vsh_len;
      uint32_t fsh_len = rd_u32(&sr);
      if (!rd_has(&sr, fsh_len)) break;
      const char *fsh = (const char *)(sr.p + sr.pos);
      sr.pos += fsh_len;
      uint32_t vsg_len = rd_u32(&sr);
      if (!rd_has(&sr, vsg_len)) break;
      sr.pos += vsg_len;
      uint32_t fsg_len = rd_u32(&sr);
      if (!rd_has(&sr, fsg_len)) break;
      sr.pos += fsg_len;
      s3d_upload_prog(h, vsh, vsh_len, fsh, fsh_len);
    } else if (op == 5u) { /* S3D_CMD_CLEAR */
      float clr[4];
      clr[0] = rd_f32(&sr);
      clr[1] = rd_f32(&sr);
      clr[2] = rd_f32(&sr);
      clr[3] = rd_f32(&sr);
      float depth = rd_f32(&sr);
      uint32_t st = rd_u32(&sr);
      uint8_t mask = rd_u8(&sr);
      if ((mask & 1u) != 0u) {
        ID3D11DeviceContext_ClearRenderTargetView(g_rd.ctx, cur_rtv, clr);
      }
      UINT ds_flags = 0u;
      if ((mask & 2u) != 0u) ds_flags |= D3D11_CLEAR_DEPTH;
      if ((mask & 4u) != 0u && !in_filter) ds_flags |= D3D11_CLEAR_STENCIL;
      if (ds_flags != 0u) {
        ID3D11DeviceContext_ClearDepthStencilView(g_rd.ctx, g_rd.msaa_dsv, ds_flags, depth, (UINT8)(st & 0xFFu));
      }
    } else if (op == 6u) { /* S3D_CMD_DRAW */
      uint32_t prog_h = rd_u32(&sr);
      uint32_t ib_h = rd_u32(&sr);
      uint32_t first_idx = rd_u32(&sr);
      uint32_t num_tris = rd_u32(&sr);
      uint8_t depth_cmp = rd_u8(&sr);
      uint8_t depth_mask = rd_u8(&sr);
      uint8_t cull_mode = rd_u8(&sr);
      uint8_t src_blend = rd_u8(&sr);
      uint8_t dst_blend = rd_u8(&sr);
      uint8_t scissor_en = rd_u8(&sr);
      int32_t sc_x = rd_i32(&sr);
      int32_t sc_y = rd_i32(&sr);
      int32_t sc_w = rd_i32(&sr);
      int32_t sc_h = rd_i32(&sr);

      uint8_t attr_cnt = rd_u8(&sr);
      S3dAttrBinding attrs[S3D_MAX_ATTRS];
      memset(attrs, 0, sizeof(attrs));
      for (uint8_t ai = 0; ai < attr_cnt; ai++) {
        uint8_t act = rd_u8(&sr);
        uint32_t vbh = rd_u32(&sr);
        uint32_t boff = rd_u32(&sr);
        uint8_t fmt = rd_u8(&sr);
        if (ai < S3D_MAX_ATTRS) {
          attrs[ai].active = act;
          attrs[ai].vb_handle = vbh;
          attrs[ai].buffer_offset = boff;
          attrs[ai].format = fmt;
        }
      }

      uint8_t tex_cnt = rd_u8(&sr);
      uint32_t tex_slots[S3D_MAX_SAMPLERS];
      for (uint32_t ti = 0; ti < S3D_MAX_SAMPLERS; ti++) tex_slots[ti] = S3D_NO_HANDLE;
      for (uint8_t ti = 0; ti < tex_cnt; ti++) {
        uint32_t th = rd_u32(&sr);
        if (ti < S3D_MAX_SAMPLERS) tex_slots[ti] = th;
      }

      uint16_t vc_cnt = rd_u16(&sr);
      size_t vc_bytes = (size_t)vc_cnt * 4u;
      if (!rd_has(&sr, vc_bytes)) break;
      const uint8_t *vc_ptr = sr.p + sr.pos;
      sr.pos += vc_bytes;

      uint16_t fc_cnt = rd_u16(&sr);
      size_t fc_bytes = (size_t)fc_cnt * 4u;
      if (!rd_has(&sr, fc_bytes)) break;
      const uint8_t *fc_ptr = sr.p + sr.pos;
      sr.pos += fc_bytes;

      if (cull_mode == 3u || num_tris == 0u) continue;
      if (prog_h >= S3D_MAX_PROGS || ib_h >= S3D_MAX_IBS) continue;
      S3dGpuProg *pr = &g_rd.s3d_progs[prog_h];
      S3dGpuIB *ib = &g_rd.s3d_ibs[ib_h];
      if (!pr->vs || !pr->ps || !ib->buf) continue;

      ID3D11InputLayout *il = s3d_get_input_layout(pr, attrs);
      if (!il) continue;

      /* Upload vc / fc constant buffers */
      D3D11_MAPPED_SUBRESOURCE m;
      if (SUCCEEDED(ID3D11DeviceContext_Map(g_rd.ctx, (ID3D11Resource *)g_rd.s3d_vs_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        memset(m.pData, 0, 256u * 16u);
        size_t copy_n = vc_bytes < (256u * 16u) ? vc_bytes : (256u * 16u);
        if (copy_n > 0u) memcpy(m.pData, vc_ptr, copy_n);
        ID3D11DeviceContext_Unmap(g_rd.ctx, (ID3D11Resource *)g_rd.s3d_vs_cb, 0);
      }
      if (SUCCEEDED(ID3D11DeviceContext_Map(g_rd.ctx, (ID3D11Resource *)g_rd.s3d_fs_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        memset(m.pData, 0, 64u * 16u);
        size_t copy_n = fc_bytes < (64u * 16u) ? fc_bytes : (64u * 16u);
        if (copy_n > 0u) memcpy(m.pData, fc_ptr, copy_n);
        ID3D11DeviceContext_Unmap(g_rd.ctx, (ID3D11Resource *)g_rd.s3d_fs_cb, 0);
      }

      /* Bind vertex streams on InputSlot 0..7 */
      ID3D11Buffer *vbs[S3D_MAX_ATTRS];
      UINT strides[S3D_MAX_ATTRS];
      UINT offsets[S3D_MAX_ATTRS];
      for (uint32_t i = 0; i < S3D_MAX_ATTRS; i++) {
        vbs[i] = NULL;
        strides[i] = 0u;
        offsets[i] = 0u;
        if (attrs[i].active && attrs[i].vb_handle < S3D_MAX_VBS) {
          S3dGpuVB *vb = &g_rd.s3d_vbs[attrs[i].vb_handle];
          if (vb->buf) {
            vbs[i] = vb->buf;
            strides[i] = vb->data32_per_vert * 4u;
          }
        }
      }

      /* Bind textures & samplers 0..7 */
      ID3D11ShaderResourceView *srvs[S3D_MAX_SAMPLERS];
      ID3D11SamplerState *samps[S3D_MAX_SAMPLERS];
      for (uint32_t i = 0; i < S3D_MAX_SAMPLERS; i++) {
        srvs[i] = (tex_slots[i] < S3D_MAX_TEXS) ? g_rd.s3d_texs[tex_slots[i]].srv : NULL;
        samps[i] = g_rd.samp_clamp;
      }

      if (scissor_en) {
        float sx = vp->Width / (float)bb_w;
        float sy = vp->Height / (float)bb_h;
        LONG x0 = (LONG)(vp->TopLeftX + (float)sc_x * sx);
        LONG y0 = (LONG)(vp->TopLeftY + (float)sc_y * sy);
        LONG x1 = (LONG)(vp->TopLeftX + (float)(sc_x + sc_w) * sx);
        LONG y1 = (LONG)(vp->TopLeftY + (float)(sc_y + sc_h) * sy);
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > (LONG)g_rd.width) x1 = (LONG)g_rd.width;
        if (y1 > (LONG)g_rd.height) y1 = (LONG)g_rd.height;
        if (x1 < x0) x1 = x0;
        if (y1 < y0) y1 = y0;
        D3D11_RECT sc_rc = { x0, y0, x1, y1 };
        ID3D11DeviceContext_RSSetScissorRects(g_rd.ctx, 1, &sc_rc);
      }

      ID3D11DeviceContext_IASetInputLayout(g_rd.ctx, il);
      ID3D11DeviceContext_IASetVertexBuffers(g_rd.ctx, 0, S3D_MAX_ATTRS, vbs, strides, offsets);
      ID3D11DeviceContext_IASetIndexBuffer(g_rd.ctx, ib->buf, DXGI_FORMAT_R16_UINT, 0u);
      ID3D11DeviceContext_VSSetShader(g_rd.ctx, pr->vs, NULL, 0);
      ID3D11DeviceContext_PSSetShader(g_rd.ctx, pr->ps, NULL, 0);
      ID3D11DeviceContext_VSSetConstantBuffers(g_rd.ctx, 0, 1, &g_rd.s3d_vs_cb);
      ID3D11DeviceContext_PSSetConstantBuffers(g_rd.ctx, 0, 1, &g_rd.s3d_fs_cb);
      ID3D11DeviceContext_PSSetShaderResources(g_rd.ctx, 0, S3D_MAX_SAMPLERS, srvs);
      ID3D11DeviceContext_PSSetSamplers(g_rd.ctx, 0, S3D_MAX_SAMPLERS, samps);
      ID3D11DeviceContext_RSSetState(g_rd.ctx, get_s3d_rs(cull_mode, scissor_en != 0u));
      ID3D11DeviceContext_OMSetDepthStencilState(
        g_rd.ctx, enable_depth ? get_s3d_ds(depth_cmp, depth_mask != 0u) : g_rd.ds_disabled, 0u);
      ID3D11DeviceContext_OMSetBlendState(g_rd.ctx, get_s3d_bs(src_blend, dst_blend), zero_blend, 0xFFFFFFFFu);

      ID3D11DeviceContext_DrawIndexed(g_rd.ctx, num_tris * 3u, first_idx, 0);
    } else {
      break;
    }
  }

  /* Restore 2D Loop-Blinn pipeline state cleanly */
  ID3D11ShaderResourceView *null_srvs[S3D_MAX_SAMPLERS];
  memset(null_srvs, 0, sizeof(null_srvs));
  ID3D11DeviceContext_PSSetShaderResources(g_rd.ctx, 0, S3D_MAX_SAMPLERS, null_srvs);
  ID3D11DeviceContext_IASetIndexBuffer(g_rd.ctx, NULL, DXGI_FORMAT_R16_UINT, 0u);
  ID3D11DeviceContext_OMSetRenderTargets(g_rd.ctx, 1, &cur_rtv, g_rd.msaa_dsv);
  ID3D11DeviceContext_RSSetViewports(g_rd.ctx, 1, vp);
  ID3D11DeviceContext_RSSetState(g_rd.ctx, g_rd.rs_nocull);
  ID3D11DeviceContext_IASetPrimitiveTopology(g_rd.ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  ID3D11DeviceContext_VSSetConstantBuffers(g_rd.ctx, 0, 1, &g_rd.draw_cb);
  ID3D11DeviceContext_PSSetConstantBuffers(g_rd.ctx, 0, 1, &g_rd.draw_cb);
  ID3D11DeviceContext_PSSetSamplers(g_rd.ctx, 0, 1, &g_rd.samp_linear);
}

/* ---- 2D D3D11 Pipeline State Cache ---- */

typedef struct {
  ID3D11InputLayout        *il;
  bool                      il_valid;
  ID3D11VertexShader       *vs;
  ID3D11PixelShader        *ps;
  ID3D11BlendState         *bs;
  ID3D11DepthStencilState  *ds;
  UINT                      ds_ref;
  ID3D11ShaderResourceView *srv0;
  bool                      srv0_valid;
  ID3D11Buffer             *vb0;
  UINT                      vb0_stride;
} CfD3dPipeCache;

static void d3d_pipe_reset(CfD3dPipeCache *pc) {
  memset(pc, 0, sizeof(*pc));
}

static void d3d_pipe_set_il(CfD3dPipeCache *pc, ID3D11InputLayout *il) {
  if (!pc->il_valid || pc->il != il) {
    ID3D11DeviceContext_IASetInputLayout(g_rd.ctx, il);
    pc->il = il;
    pc->il_valid = true;
  }
}

static void d3d_pipe_set_vs(CfD3dPipeCache *pc, ID3D11VertexShader *vs) {
  if (pc->vs != vs) {
    ID3D11DeviceContext_VSSetShader(g_rd.ctx, vs, NULL, 0);
    pc->vs = vs;
  }
}

static void d3d_pipe_set_ps(CfD3dPipeCache *pc, ID3D11PixelShader *ps) {
  if (pc->ps != ps) {
    ID3D11DeviceContext_PSSetShader(g_rd.ctx, ps, NULL, 0);
    pc->ps = ps;
  }
}

static void d3d_pipe_set_bs(CfD3dPipeCache *pc, ID3D11BlendState *bs, const float zero_blend[4]) {
  if (pc->bs != bs) {
    ID3D11DeviceContext_OMSetBlendState(g_rd.ctx, bs, zero_blend, 0xFFFFFFFFu);
    pc->bs = bs;
  }
}

static void d3d_pipe_set_ds(CfD3dPipeCache *pc, ID3D11DepthStencilState *ds, UINT ref) {
  if (pc->ds != ds || pc->ds_ref != ref) {
    ID3D11DeviceContext_OMSetDepthStencilState(g_rd.ctx, ds, ref);
    pc->ds = ds;
    pc->ds_ref = ref;
  }
}

static void d3d_pipe_set_srv0(CfD3dPipeCache *pc, ID3D11ShaderResourceView *srv) {
  if (!pc->srv0_valid || pc->srv0 != srv) {
    ID3D11DeviceContext_PSSetShaderResources(g_rd.ctx, 0, 1, &srv);
    pc->srv0 = srv;
    pc->srv0_valid = true;
  }
}

static void d3d_pipe_set_vb0(CfD3dPipeCache *pc, ID3D11Buffer *vb, UINT stride) {
  if (pc->vb0 != vb || pc->vb0_stride != stride) {
    UINT offset = 0u;
    ID3D11DeviceContext_IASetVertexBuffers(g_rd.ctx, 0, 1, &vb, &stride, &offset);
    pc->vb0 = vb;
    pc->vb0_stride = stride;
  }
}

/* ---- CFGR v1..3 Command-Buffer Execution ---- */

bool cf_d3d11_execute_cmdbuf(const uint8_t *cmd, size_t cmd_len, bool present) {
  if (!g_rd.device || !cmd || cmd_len < 24u) return false;
  BufRd r = { cmd, cmd_len, 0 };
  uint32_t magic = rd_u32(&r);
  if (magic != 0x52474643u) return false; /* "CFGR" */
  uint16_t ver = rd_u16(&r);
  if (ver < 1u || ver > 3u) return false; /* versions 1..3 */
  (void)rd_u16(&r); /* flags */
  float stage_min_x = rd_f32(&r);
  float stage_min_y = rd_f32(&r);
  float stage_w = rd_f32(&r);
  float stage_h = rd_f32(&r);
  if (stage_w < 1.0f) stage_w = 800.0f;
  if (stage_h < 1.0f) stage_h = 500.0f;

  /* Letterbox aspect-preserving viewport fitting SWF stage into render target */
  float sx = (float)g_rd.width / stage_w;
  float sy = (float)g_rd.height / stage_h;
  float scale = (sx < sy) ? sx : sy;
  float vp_w = stage_w * scale;
  float vp_h = stage_h * scale;
  float vp_x = ((float)g_rd.width - vp_w) * 0.5f;
  float vp_y = ((float)g_rd.height - vp_h) * 0.5f;

  D3D11_VIEWPORT vp = { vp_x, vp_y, vp_w, vp_h, 0.0f, 1.0f };
  ID3D11RenderTargetView *cur_rtv = g_rd.msaa_rtv;
  ID3D11DeviceContext_OMSetRenderTargets(g_rd.ctx, 1, &cur_rtv, g_rd.msaa_dsv);
  ID3D11DeviceContext_RSSetViewports(g_rd.ctx, 1, &vp);
  ID3D11DeviceContext_RSSetState(g_rd.ctx, g_rd.rs_nocull);
  ID3D11DeviceContext_IASetPrimitiveTopology(g_rd.ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  ID3D11DeviceContext_VSSetConstantBuffers(g_rd.ctx, 0, 1, &g_rd.draw_cb);
  ID3D11DeviceContext_PSSetConstantBuffers(g_rd.ctx, 0, 1, &g_rd.draw_cb);
  ID3D11DeviceContext_PSSetSamplers(g_rd.ctx, 0, 1, &g_rd.samp_linear);

  float black[4] = { 0.04f, 0.05f, 0.09f, 1.0f };
  ID3D11DeviceContext_ClearRenderTargetView(g_rd.ctx, g_rd.msaa_rtv, black);
  ID3D11DeviceContext_ClearDepthStencilView(
    g_rd.ctx, g_rd.msaa_dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0u);

  const float zero_blend[4] = { 0, 0, 0, 0 };
  CfD3dPipeCache pc;
  d3d_pipe_reset(&pc);
  uint8_t cur_blend = 0u; /* Reset to Normal at every frame start */
  uint8_t cur_clip_lvl = 0u;
  CfFilterStackFrame filt_stack[CF_FILTER_MAX_DEPTH];
  uint32_t filt_depth = 0u;
  uint32_t filt_overflow = 0u;

  while (r.pos < r.len) {
    uint8_t op = rd_u8(&r);
    if (op == 0xFFu) break; /* CMD_END */

    if (op == 1u) { /* CMD_CLEAR */
      float clr[4];
      clr[0] = (float)rd_u8(&r) / 255.0f;
      clr[1] = (float)rd_u8(&r) / 255.0f;
      clr[2] = (float)rd_u8(&r) / 255.0f;
      clr[3] = (float)rd_u8(&r) / 255.0f;
      ID3D11DeviceContext_ClearRenderTargetView(g_rd.ctx, cur_rtv, clr);
      if (filt_depth > 0u) {
        CfFilterStackFrame *top = &filt_stack[filt_depth - 1u];
        top->has_drawn = true;
        filt_union_dirty(top, 0.0f, 0.0f, (float)g_rd.width, (float)g_rd.height);
      }
    } else if (op == 2u) { /* CMD_UPLOAD_TEX_RGBA */
      uint16_t tid = rd_u16(&r);
      uint16_t tw = rd_u16(&r);
      uint16_t th = rd_u16(&r);
      uint32_t blen = rd_u32(&r);
      if (!rd_has(&r, blen)) break;
      if ((size_t)blen >= (size_t)tw * (size_t)th * 4u) {
        upload_rgba_texture(tid, tw, th, r.p + r.pos);
        pc.srv0_valid = false;
      }
      r.pos += blen;
    } else if (op == 3u) { /* CMD_UPLOAD_TEX_JPEG */
      uint16_t tid = rd_u16(&r);
      (void)rd_u16(&r);
      (void)rd_u16(&r);
      uint32_t jlen = rd_u32(&r);
      uint32_t alen = rd_u32(&r);
      if (!rd_has(&r, (size_t)jlen + (size_t)alen)) break;
      const uint8_t *jp = r.p + r.pos; r.pos += jlen;
      const uint8_t *ap = (alen > 0) ? (r.p + r.pos) : NULL; r.pos += alen;
      upload_jpeg_texture(tid, jp, jlen, ap, alen);
      pc.srv0_valid = false;
    } else if (op == 4u) { /* CMD_EVICT_TEX */
      uint16_t tid = rd_u16(&r);
      if (g_rd.textures[tid]) { free_gpu_texture(g_rd.textures[tid]); g_rd.textures[tid] = NULL; }
      pc.srv0_valid = false;
    } else if (op == 5u) { /* CMD_UPLOAD_SHAPE */
      uint16_t cid = rd_u16(&r);
      uint8_t flags = rd_u8(&r);
      uint16_t lcnt = rd_u16(&r);
      bool use_dynamic = (cid >= 0xE800u);
      GpuShape *sh = NULL;
      if (use_dynamic && g_rd.shapes[cid]) {
        sh = g_rd.shapes[cid];
        sh->flags = flags;
        sh->has_bbox = false;
        sh->layer_count = lcnt;
        if (lcnt > sh->layer_cap) {
          GpuShapeLayer *nl = (GpuShapeLayer *)realloc(sh->layers, (size_t)lcnt * sizeof(GpuShapeLayer));
          if (!nl) { free_gpu_shape(sh); g_rd.shapes[cid] = NULL; break; }
          memset(nl + sh->layer_cap, 0, (size_t)(lcnt - sh->layer_cap) * sizeof(GpuShapeLayer));
          sh->layers = nl;
          sh->layer_cap = lcnt;
        }
      } else {
        if (g_rd.shapes[cid]) { free_gpu_shape(g_rd.shapes[cid]); g_rd.shapes[cid] = NULL; }
        sh = (GpuShape *)calloc(1, sizeof(GpuShape));
        sh->char_id = cid;
        sh->flags = flags;
        sh->layer_count = lcnt;
        sh->layer_cap = lcnt;
        sh->layers = lcnt ? (GpuShapeLayer *)calloc(lcnt, sizeof(GpuShapeLayer)) : NULL;
        g_rd.shapes[cid] = sh;
      }
      pc.vb0 = NULL;
      for (uint16_t li = 0; li < lcnt; li++) {
        GpuShapeLayer *ly = &sh->layers[li];
        uint16_t fcnt = rd_u16(&r);
        ly->fill_count = fcnt;
        if (fcnt > ly->fill_cap) {
          GpuFillBatch *nf = (GpuFillBatch *)realloc(ly->fills, (size_t)fcnt * sizeof(GpuFillBatch));
          if (!nf) { ly->fill_count = 0; break; }
          memset(nf + ly->fill_cap, 0, (size_t)(fcnt - ly->fill_cap) * sizeof(GpuFillBatch));
          ly->fills = nf;
          ly->fill_cap = fcnt;
        }
        for (uint16_t fi = 0; fi < fcnt; fi++) {
          GpuFillBatch *fb = &ly->fills[fi];
          fb->fill_kind = rd_u8(&r);
          fb->spread_mode = rd_u8(&r);
          fb->bitmap_clipped = rd_u8(&r);
          fb->stop_count = rd_u8(&r);
          fb->bitmap_id = rd_u16(&r);
          fb->solid[0] = (float)rd_u8(&r) / 255.0f;
          fb->solid[1] = (float)rd_u8(&r) / 255.0f;
          fb->solid[2] = (float)rd_u8(&r) / 255.0f;
          fb->solid[3] = (float)rd_u8(&r) / 255.0f;
          fb->focal_point = rd_f32(&r);
          for (int k = 0; k < 6; k++) fb->inv_mat[k] = rd_f32(&r);
          for (int k = 0; k < 4; k++) fb->bbox[k] = rd_f32(&r);
          for (uint8_t si = 0; si < fb->stop_count; si++) {
            float rat = (float)rd_u8(&r) / 255.0f;
            float cr = (float)rd_u8(&r) / 255.0f;
            float cg = (float)rd_u8(&r) / 255.0f;
            float cb = (float)rd_u8(&r) / 255.0f;
            float ca = (float)rd_u8(&r) / 255.0f;
            if (si < 16u) {
              fb->grad_ratios[si] = rat;
              fb->grad_colors[si][0] = cr; fb->grad_colors[si][1] = cg;
              fb->grad_colors[si][2] = cb; fb->grad_colors[si][3] = ca;
            }
          }
          fb->tri_count = rd_u32(&r);
          size_t vbytes = (size_t)fb->tri_count * 3u * 4u * sizeof(float);
          if (!rd_has(&r, vbytes)) { fb->tri_count = 0; break; }
          if (vbytes > 0) {
            if (use_dynamic) {
              upload_dynamic_vb(&fb->vb, &fb->vb_cap, &fb->vb_dynamic, r.p + r.pos, vbytes);
            } else {
              fb->vb = create_immutable_vb(r.p + r.pos, vbytes);
            }
            if (!sh->has_bbox) {
              memcpy(sh->bbox, fb->bbox, sizeof(sh->bbox));
              sh->has_bbox = true;
            } else {
              if (fb->bbox[0] < sh->bbox[0]) sh->bbox[0] = fb->bbox[0];
              if (fb->bbox[1] < sh->bbox[1]) sh->bbox[1] = fb->bbox[1];
              if (fb->bbox[2] > sh->bbox[2]) sh->bbox[2] = fb->bbox[2];
              if (fb->bbox[3] > sh->bbox[3]) sh->bbox[3] = fb->bbox[3];
            }
          }
          r.pos += vbytes;
        }
        uint16_t scnt = rd_u16(&r);
        ly->stroke_count = scnt;
        if (scnt > ly->stroke_cap) {
          GpuStrokeBatch *ns = (GpuStrokeBatch *)realloc(ly->strokes, (size_t)scnt * sizeof(GpuStrokeBatch));
          if (!ns) { ly->stroke_count = 0; break; }
          memset(ns + ly->stroke_cap, 0, (size_t)(scnt - ly->stroke_cap) * sizeof(GpuStrokeBatch));
          ly->strokes = ns;
          ly->stroke_cap = scnt;
        }
        for (uint16_t si = 0; si < scnt; si++) {
          GpuStrokeBatch *sb = &ly->strokes[si];
          sb->color[0] = (float)rd_u8(&r) / 255.0f;
          sb->color[1] = (float)rd_u8(&r) / 255.0f;
          sb->color[2] = (float)rd_u8(&r) / 255.0f;
          sb->color[3] = (float)rd_u8(&r) / 255.0f;
          sb->tri_count = rd_u32(&r);
          size_t vbytes = (size_t)sb->tri_count * 3u * 2u * sizeof(float);
          if (!rd_has(&r, vbytes)) { sb->tri_count = 0; break; }
          if (vbytes > 0) {
            if (use_dynamic) {
              upload_dynamic_vb(&sb->vb, &sb->vb_cap, &sb->vb_dynamic, r.p + r.pos, vbytes);
            } else {
              sb->vb = create_immutable_vb(r.p + r.pos, vbytes);
            }
            const uint8_t *sp = r.p + r.pos;
            uint32_t vcnt = sb->tri_count * 3u;
            for (uint32_t vi = 0; vi < vcnt; vi++) {
              float vx, vy;
              memcpy(&vx, sp + (size_t)vi * 8u, 4u);
              memcpy(&vy, sp + (size_t)vi * 8u + 4u, 4u);
              if (!sh->has_bbox) {
                sh->bbox[0] = vx; sh->bbox[1] = vy; sh->bbox[2] = vx; sh->bbox[3] = vy;
                sh->has_bbox = true;
              } else {
                if (vx < sh->bbox[0]) sh->bbox[0] = vx;
                if (vy < sh->bbox[1]) sh->bbox[1] = vy;
                if (vx > sh->bbox[2]) sh->bbox[2] = vx;
                if (vy > sh->bbox[3]) sh->bbox[3] = vy;
              }
            }
          }
          r.pos += vbytes;
        }
      }
    } else if (op == 6u) { /* CMD_EVICT_SHAPE */
      uint16_t cid = rd_u16(&r);
      if (g_rd.shapes[cid]) { free_gpu_shape(g_rd.shapes[cid]); g_rd.shapes[cid] = NULL; }
      pc.vb0 = NULL;
    } else if (op == 7u) { /* CMD_DRAW_SHAPE */
      uint16_t cid = rd_u16(&r);
      uint8_t clip_lvl = rd_u8(&r);
      uint8_t is_mask_push = rd_u8(&r) & 1u;
      float ma = rd_f32(&r), mb = rd_f32(&r), mc = rd_f32(&r), md = rd_f32(&r), mtx = rd_f32(&r), mty = rd_f32(&r);
      float cxm[4], cxa[4];
      for (int k = 0; k < 4; k++) cxm[k] = rd_f32(&r);
      for (int k = 0; k < 4; k++) cxa[k] = rd_f32(&r);

      cur_clip_lvl = is_mask_push ? (uint8_t)(clip_lvl + 1u) : clip_lvl;

      GpuShape *sh = g_rd.shapes[cid];
      if (!sh) continue;

      if (filt_depth > 0u && !is_mask_push) {
        CfFilterStackFrame *top = &filt_stack[filt_depth - 1u];
        top->has_drawn = true;
        if (sh->has_bbox) {
          float bx0 = sh->bbox[0], by0 = sh->bbox[1], bx1 = sh->bbox[2], by1 = sh->bbox[3];
          float sx0 = ma * bx0 + mc * by0 + mtx, sy0 = mb * bx0 + md * by0 + mty;
          float sx1 = ma * bx1 + mc * by0 + mtx, sy1 = mb * bx1 + md * by0 + mty;
          float sx2 = ma * bx1 + mc * by1 + mtx, sy2 = mb * bx1 + md * by1 + mty;
          float sx3 = ma * bx0 + mc * by1 + mtx, sy3 = mb * bx0 + md * by1 + mty;
          float lo_sx = fminf(fminf(sx0, sx1), fminf(sx2, sx3));
          float hi_sx = fmaxf(fmaxf(sx0, sx1), fmaxf(sx2, sx3));
          float lo_sy = fminf(fminf(sy0, sy1), fminf(sy2, sy3));
          float hi_sy = fmaxf(fmaxf(sy0, sy1), fmaxf(sy2, sy3));
          float px0 = vp_x + (lo_sx - stage_min_x) * scale - 2.0f;
          float py0 = vp_y + (lo_sy - stage_min_y) * scale - 2.0f;
          float px1 = vp_x + (hi_sx - stage_min_x) * scale + 2.0f;
          float py1 = vp_y + (hi_sy - stage_min_y) * scale + 2.0f;
          filt_union_dirty(top, px0, py0, px1, py1);
        } else {
          filt_union_dirty(top, 0.0f, 0.0f, (float)g_rd.width, (float)g_rd.height);
        }
      }

      FlashDrawCB cb;
      memset(&cb, 0, sizeof(cb));
      cb.mat_row0[0] = ma; cb.mat_row0[1] = mc; cb.mat_row0[2] = mtx;
      cb.mat_row1[0] = mb; cb.mat_row1[1] = md; cb.mat_row1[2] = mty;
      cb.stage_rect[0] = stage_min_x; cb.stage_rect[1] = stage_min_y;
      cb.stage_rect[2] = 1.0f / stage_w; cb.stage_rect[3] = 1.0f / stage_h;
      memcpy(cb.cx_mul, cxm, sizeof(cxm));
      memcpy(cb.cx_add, cxa, sizeof(cxa));

      UINT ref_pass1 = (UINT)(clip_lvl << 1);
      UINT ref_pass2 = (UINT)((clip_lvl << 1) | 1u);
      ID3D11BlendState *active_bs = get_flash_blend_state(cur_blend);

      for (uint16_t li = 0; li < sh->layer_count; li++) {
        GpuShapeLayer *ly = &sh->layers[li];

        /* 1. Fills via Stencil-Then-Cover + Per-Sample 4x MSAA Loop-Blinn */
        for (uint16_t fi = 0; fi < ly->fill_count; fi++) {
          GpuFillBatch *fb = &ly->fills[fi];
          if (!fb->vb || fb->tri_count == 0) continue;

          cb.inv_fill0[0] = fb->inv_mat[0]; cb.inv_fill0[1] = fb->inv_mat[2]; cb.inv_fill0[2] = fb->inv_mat[4];
          cb.inv_fill1[0] = fb->inv_mat[1]; cb.inv_fill1[1] = fb->inv_mat[3]; cb.inv_fill1[2] = fb->inv_mat[5];
          memcpy(cb.solid_color, fb->solid, sizeof(fb->solid));
          memcpy(cb.bbox, fb->bbox, sizeof(fb->bbox));
          cb.fill_params[0] = (float)fb->fill_kind;
          cb.fill_params[1] = (float)fb->spread_mode;
          cb.fill_params[2] = fb->focal_point;
          cb.fill_params[3] = (float)fb->stop_count;

          ID3D11ShaderResourceView *srv = NULL;
          cb.tex_params[0] = 1.0f; cb.tex_params[1] = 1.0f;
          cb.tex_params[2] = (float)fb->bitmap_clipped;
          cb.tex_params[3] = 0.0f;
          if (fb->fill_kind == 4u && g_rd.textures[fb->bitmap_id]) {
            GpuTexture *gt = g_rd.textures[fb->bitmap_id];
            srv = gt->srv;
            cb.tex_params[0] = 1.0f / (float)gt->width;
            cb.tex_params[1] = 1.0f / (float)gt->height;
            cb.tex_params[3] = 1.0f;
          }
          for (uint8_t si = 0; si < fb->stop_count && si < 16u; si++) {
            memcpy(cb.grad_colors[si], fb->grad_colors[si], 16u);
            cb.grad_ratios[si >> 2][si & 3] = fb->grad_ratios[si];
          }
          update_cb(&cb);

          /* Pass 1: Loop-Blinn Stencil Invert on bit 0 (ColorWriteEnable = 0!) */
          d3d_pipe_set_il(&pc, g_rd.il_stencil);
          d3d_pipe_set_vb0(&pc, fb->vb, 16u);
          d3d_pipe_set_vs(&pc, g_rd.vs_stencil);
          d3d_pipe_set_ps(&pc, g_rd.ps_stencil);
          d3d_pipe_set_bs(&pc, g_rd.bs_none, zero_blend);
          d3d_pipe_set_ds(&pc, g_rd.ds_pass1_invert, ref_pass1);
          ID3D11DeviceContext_Draw(g_rd.ctx, fb->tri_count * 3u, 0);

          /* Pass 2: Cover Quad (normal shaded fill with active BlendMode OR atomic clip-mask push!) */
          d3d_pipe_set_il(&pc, NULL);
          d3d_pipe_set_vs(&pc, g_rd.vs_cover);
          if (is_mask_push) {
            d3d_pipe_set_ps(&pc, g_rd.ps_noop);
            d3d_pipe_set_bs(&pc, g_rd.bs_none, zero_blend);
            d3d_pipe_set_ds(&pc, g_rd.ds_clip_push, ref_pass2);
          } else {
            d3d_pipe_set_ps(&pc, g_rd.ps_cover);
            d3d_pipe_set_srv0(&pc, srv);
            d3d_pipe_set_bs(&pc, active_bs, zero_blend);
            d3d_pipe_set_ds(&pc, g_rd.ds_pass2_cover, ref_pass2);
          }
          ID3D11DeviceContext_Draw(g_rd.ctx, 6u, 0);
        }

        /* 2. Strokes (skipped during mask push; Flash masks use fills only) */
        if (!is_mask_push) {
          for (uint16_t si = 0; si < ly->stroke_count; si++) {
            GpuStrokeBatch *sb = &ly->strokes[si];
            if (!sb->vb || sb->tri_count == 0) continue;
            memcpy(cb.solid_color, sb->color, sizeof(sb->color));
            update_cb(&cb);

            d3d_pipe_set_il(&pc, g_rd.il_stroke);
            d3d_pipe_set_vb0(&pc, sb->vb, 8u);
            d3d_pipe_set_vs(&pc, g_rd.vs_stroke);
            d3d_pipe_set_ps(&pc, g_rd.ps_stroke);
            d3d_pipe_set_bs(&pc, active_bs, zero_blend);
            d3d_pipe_set_ds(&pc, g_rd.ds_stroke, ref_pass1);
            ID3D11DeviceContext_Draw(g_rd.ctx, sb->tri_count * 3u, 0);
          }
        }
      }
    } else if (op == 8u) { /* CMD_CLIP_POP */
      uint8_t target_lvl = rd_u8(&r);
      cur_clip_lvl = target_lvl;
      d3d_pipe_set_il(&pc, NULL);
      d3d_pipe_set_vs(&pc, g_rd.vs_full);
      d3d_pipe_set_ps(&pc, g_rd.ps_noop);
      d3d_pipe_set_bs(&pc, g_rd.bs_none, zero_blend);
      d3d_pipe_set_ds(&pc, g_rd.ds_clip_pop, (UINT)(target_lvl << 1));
      ID3D11DeviceContext_Draw(g_rd.ctx, 3u, 0);
    } else if (op == 9u) { /* CMD_SET_BLEND */
      uint8_t mode = rd_u8(&r);
      if (mode > 14u) mode = 0u;
      if (filt_depth > 0u && filt_overflow == 0u) {
        CfFilterStackFrame *top = &filt_stack[filt_depth - 1u];
        if (!top->has_drawn && !top->captured_blend) {
          /* Node's own BlendMode applies when compositing the filtered RT onto parent */
          top->composite_blend = mode;
          top->captured_blend = true;
        } else {
          cur_blend = mode;
        }
      } else {
        cur_blend = mode;
      }
    } else if (op == 10u) { /* CMD_FILTER_BEGIN */
      (void)rd_u8(&r); /* filterCount */
      if (filt_overflow == 0u && filt_depth < CF_FILTER_MAX_DEPTH && ensure_filter_level(filt_depth)) {
        if (filt_depth > 0u) {
          filt_stack[filt_depth - 1u].has_drawn = true;
        }
        CfFilterStackFrame *fr = &filt_stack[filt_depth];
        fr->saved_blend = cur_blend;
        fr->composite_blend = cur_blend;
        fr->entry_clip_lvl = cur_clip_lvl;
        fr->captured_blend = false;
        fr->has_drawn = false;
        fr->has_dirty = false;
        fr->dirty_x0 = 0.0f; fr->dirty_y0 = 0.0f; fr->dirty_x1 = 0.0f; fr->dirty_y1 = 0.0f;
        cur_blend = 0u; /* draw node into already-transparent offscreen RT using normal blend */
        cur_rtv = g_rd.filt_msaa_rtv[filt_depth];
        filt_depth++;
        ID3D11DeviceContext_OMSetRenderTargets(g_rd.ctx, 1, &cur_rtv, g_rd.msaa_dsv);
      } else {
        filt_overflow++;
      }
    } else if (op == 11u) { /* CMD_FILTER_END */
      uint8_t fcnt = rd_u8(&r);
      CfFilterSpec specs[CF_FILTER_MAX_SPECS];
      uint32_t spec_n = 0u;
      for (uint8_t fi = 0; fi < fcnt; fi++) {
        CfFilterSpec tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.kind = rd_u8(&r);
        tmp.color[0] = (float)rd_u8(&r) / 255.0f;
        tmp.color[1] = (float)rd_u8(&r) / 255.0f;
        tmp.color[2] = (float)rd_u8(&r) / 255.0f;
        tmp.color[3] = (float)rd_u8(&r) / 255.0f;
        tmp.blur_x = rd_f32(&r);
        tmp.blur_y = rd_f32(&r);
        tmp.strength = rd_f32(&r);
        tmp.distance = rd_f32(&r);
        tmp.angle_rad = rd_f32(&r);
        tmp.passes = rd_u8(&r);
        tmp.flags = rd_u8(&r);
        if (tmp.kind == 4u) {
          for (int mi = 0; mi < 20; mi++) tmp.matrix[mi] = rd_f32(&r);
        } else if (tmp.kind == 5u) { /* FILTER_CONVOLUTION */
          tmp.conv_mx = rd_u8(&r);
          tmp.conv_my = rd_u8(&r);
          tmp.conv_divisor = rd_f32(&r);
          tmp.conv_bias = rd_f32(&r);
          uint32_t total = (uint32_t)tmp.conv_mx * (uint32_t)tmp.conv_my;
          for (uint32_t mi = 0u; mi < total; mi++) {
            float v = rd_f32(&r);
            if (mi < 25u) tmp.conv_mat[mi] = v;
          }
        } else if (tmp.kind == 6u) { /* FILTER_DISPLACEMENT */
          tmp.disp_tex_id = rd_u16(&r);
          tmp.disp_comp_x = rd_u8(&r);
          tmp.disp_comp_y = rd_u8(&r);
          tmp.disp_scale_x = rd_f32(&r);
          tmp.disp_scale_y = rd_f32(&r);
          tmp.disp_mode = rd_u8(&r);
          tmp.disp_map_x = rd_f32(&r);
          tmp.disp_map_y = rd_f32(&r);
        } else if (tmp.kind == 7u || tmp.kind == 8u) { /* FILTER_GRADIENT_GLOW / FILTER_GRADIENT_BEVEL */
          uint8_t sc = rd_u8(&r);
          tmp.grad_stop_count = (sc <= 8u) ? sc : 8u;
          for (uint8_t si = 0u; si < sc; si++) {
            float rat = (float)rd_u8(&r) / 255.0f;
            float cr  = (float)rd_u8(&r) / 255.0f;
            float cg  = (float)rd_u8(&r) / 255.0f;
            float cb  = (float)rd_u8(&r) / 255.0f;
            float ca  = (float)rd_u8(&r) / 255.0f;
            if (si < 8u) {
              tmp.grad_ratios[si] = rat;
              tmp.grad_colors[si][0] = cr;
              tmp.grad_colors[si][1] = cg;
              tmp.grad_colors[si][2] = cb;
              tmp.grad_colors[si][3] = ca;
            }
          }
        }
        if (spec_n < CF_FILTER_MAX_SPECS) {
          specs[spec_n++] = tmp;
        }
      }
      if (filt_overflow > 0u) {
        filt_overflow--;
      } else if (filt_depth > 0u) {
        uint32_t lvl = --filt_depth;
        CfFilterStackFrame fe = filt_stack[lvl];
        ID3D11RenderTargetView *parent_rtv = (filt_depth == 0u)
          ? g_rd.msaa_rtv : g_rd.filt_msaa_rtv[filt_depth - 1u];

        bool needs_full = false;
        float pad_x = 4.0f, pad_y = 4.0f;
        for (uint32_t fi = 0; fi < spec_n; fi++) {
          const CfFilterSpec *sp = &specs[fi];
          uint32_t np = sp->passes;
          if (np < 1u) np = 1u;
          if (np > 3u) np = 3u;
          if (sp->kind == 6u) {
            needs_full = true;
          } else if (sp->kind == 5u) {
            if ((sp->flags & 1u) == 0u && fabsf(sp->conv_bias) > 0.5f) needs_full = true;
            pad_x += 4.0f; pad_y += 4.0f;
          } else if (sp->kind != 4u) {
            float rx = sp->blur_x * scale;
            float ry = sp->blur_y * scale;
            float spx = flash_blur_step_px(rx);
            float spy = flash_blur_step_px(ry);
            float bx_p = (spx > 0.0f) ? (ceilf(spx * 4.0f + 1.0f) * (float)np) : 0.0f;
            float by_p = (spy > 0.0f) ? (ceilf(spy * 4.0f + 1.0f) * (float)np) : 0.0f;
            float dp = (sp->kind == 1u || sp->kind == 2u) ? 0.0f : ceilf(fabsf(sp->distance * scale));
            pad_x += bx_p + dp + 4.0f;
            pad_y += by_p + dp + 4.0f;
          }
        }

        if (fe.has_drawn || needs_full) {
          D3D11_RECT dirty_rc = fe.has_dirty
            ? clamp_filter_rect(fe.dirty_x0, fe.dirty_y0, fe.dirty_x1, fe.dirty_y1)
            : clamp_filter_rect(0.0f, 0.0f, 0.0f, 0.0f);
          D3D11_RECT out_rc = needs_full
            ? clamp_filter_rect(0.0f, 0.0f, (float)g_rd.width, (float)g_rd.height)
            : (fe.has_dirty
                ? clamp_filter_rect(fe.dirty_x0 - pad_x, fe.dirty_y0 - pad_y,
                                    fe.dirty_x1 + pad_x, fe.dirty_y1 + pad_y)
                : clamp_filter_rect(0.0f, 0.0f, 0.0f, 0.0f));

          execute_filter_chain(lvl, parent_rtv, fe.composite_blend, fe.entry_clip_lvl,
                               &dirty_rc, &out_rc, specs, spec_n,
                               stage_min_x, stage_min_y, vp_x, vp_y, scale);

          if (filt_depth > 0u && out_rc.right > out_rc.left && out_rc.bottom > out_rc.top) {
            CfFilterStackFrame *ptop = &filt_stack[filt_depth - 1u];
            ptop->has_drawn = true;
            filt_union_dirty(ptop, (float)out_rc.left, (float)out_rc.top,
                             (float)out_rc.right, (float)out_rc.bottom);
          }

          /* Restore parent RT + letterboxed stage viewport + 2D pipeline state */
          cur_rtv = parent_rtv;
          cur_blend = fe.saved_blend;
          ID3D11DeviceContext_OMSetRenderTargets(g_rd.ctx, 1, &cur_rtv, g_rd.msaa_dsv);
          ID3D11DeviceContext_RSSetViewports(g_rd.ctx, 1, &vp);
          ID3D11DeviceContext_RSSetState(g_rd.ctx, g_rd.rs_nocull);
          ID3D11DeviceContext_IASetPrimitiveTopology(g_rd.ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
          ID3D11DeviceContext_VSSetConstantBuffers(g_rd.ctx, 0, 1, &g_rd.draw_cb);
          ID3D11DeviceContext_PSSetConstantBuffers(g_rd.ctx, 0, 1, &g_rd.draw_cb);
          ID3D11DeviceContext_PSSetSamplers(g_rd.ctx, 0, 1, &g_rd.samp_linear);
          d3d_pipe_reset(&pc);
        } else {
          /* Empty filter scope: filt_msaa_tex[lvl] is still untouched & transparent! */
          cur_rtv = parent_rtv;
          cur_blend = fe.saved_blend;
          ID3D11DeviceContext_OMSetRenderTargets(g_rd.ctx, 1, &cur_rtv, g_rd.msaa_dsv);
        }
      }
    } else if (op == 12u) { /* CMD_STAGE3D_STREAM */
      uint32_t slen = rd_u32(&r);
      if (!rd_has(&r, slen)) break;
      const uint8_t *sptr = r.p + r.pos;
      r.pos += slen;
      if (filt_depth > 0u) {
        CfFilterStackFrame *top = &filt_stack[filt_depth - 1u];
        top->has_drawn = true;
        filt_union_dirty(top, 0.0f, 0.0f, (float)g_rd.width, (float)g_rd.height);
      }
      execute_stage3d_stream(sptr, slen, cur_rtv, &vp, filt_depth > 0u);
      d3d_pipe_reset(&pc);
    } else {
      break;
    }
  }

  /* Safety: if a truncated command stream left open filters, clear them so next frame is clean */
  while (filt_depth > 0u) {
    uint32_t lvl = --filt_depth;
    if (g_rd.filt_msaa_rtv[lvl]) {
      const float transparent[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
      ID3D11DeviceContext_ClearRenderTargetView(g_rd.ctx, g_rd.filt_msaa_rtv[lvl], transparent);
    }
  }

  /* Resolve 4x MSAA render target into swapchain backbuffer or offscreen target */
  if (g_rd.swapchain) {
    ID3D11Texture2D *bb = NULL;
    if (SUCCEEDED(IDXGISwapChain_GetBuffer(g_rd.swapchain, 0, &kIID_ID3D11Texture2D, (void **)&bb))) {
      if (g_rd.msaa_samples > 1) {
        ID3D11DeviceContext_ResolveSubresource(g_rd.ctx, (ID3D11Resource *)bb, 0,
                                               (ID3D11Resource *)g_rd.msaa_rt, 0,
                                               DXGI_FORMAT_B8G8R8A8_UNORM);
      } else {
        ID3D11DeviceContext_CopyResource(g_rd.ctx, (ID3D11Resource *)bb, (ID3D11Resource *)g_rd.msaa_rt);
      }
      SAFE_RELEASE(ID3D11Texture2D, bb);
    }
    if (present) {
      IDXGISwapChain_Present(g_rd.swapchain, 1, 0);
    }
  } else if (g_rd.resolve_tex) {
    if (g_rd.msaa_samples > 1) {
      ID3D11DeviceContext_ResolveSubresource(g_rd.ctx, (ID3D11Resource *)g_rd.resolve_tex, 0,
                                             (ID3D11Resource *)g_rd.msaa_rt, 0,
                                             DXGI_FORMAT_B8G8R8A8_UNORM);
    } else {
      ID3D11DeviceContext_CopyResource(g_rd.ctx, (ID3D11Resource *)g_rd.resolve_tex, (ID3D11Resource *)g_rd.msaa_rt);
    }
    ID3D11DeviceContext_Flush(g_rd.ctx);
  }
  return true;
}

/* ---- Headless GPU Screenshot Readback (32-bit BGRA BMP) ---- */

bool cf_d3d11_save_bmp(const char *path) {
  ID3D11Texture2D *src_tex = g_rd.resolve_tex;
  if (!src_tex && g_rd.swapchain) {
    IDXGISwapChain_GetBuffer(g_rd.swapchain, 0, &kIID_ID3D11Texture2D, (void **)&src_tex);
  }
  if (!src_tex) return false;

  D3D11_TEXTURE2D_DESC sd;
  memset(&sd, 0, sizeof(sd));
  sd.Width = g_rd.width;
  sd.Height = g_rd.height;
  sd.MipLevels = 1;
  sd.ArraySize = 1;
  sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  sd.SampleDesc.Count = 1;
  sd.Usage = D3D11_USAGE_STAGING;
  sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

  ID3D11Texture2D *staging = NULL;
  if (FAILED(ID3D11Device_CreateTexture2D(g_rd.device, &sd, NULL, &staging))) {
    if (src_tex != g_rd.resolve_tex) SAFE_RELEASE(ID3D11Texture2D, src_tex);
    return false;
  }

  ID3D11DeviceContext_CopyResource(g_rd.ctx, (ID3D11Resource *)staging, (ID3D11Resource *)src_tex);
  if (src_tex != g_rd.resolve_tex) SAFE_RELEASE(ID3D11Texture2D, src_tex);

  D3D11_MAPPED_SUBRESOURCE m;
  bool ok = false;
  if (SUCCEEDED(ID3D11DeviceContext_Map(g_rd.ctx, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &m))) {
    FILE *f = fopen(path, "wb");
    if (f) {
      uint32_t w = g_rd.width, h = g_rd.height;
      uint32_t img_bytes = w * h * 4u;
      uint32_t file_size = 54u + img_bytes;
      uint8_t hdr[54];
      memset(hdr, 0, sizeof(hdr));
      hdr[0] = 'B'; hdr[1] = 'M';
      memcpy(hdr + 2, &file_size, 4);
      uint32_t off = 54u; memcpy(hdr + 10, &off, 4);
      uint32_t dib = 40u; memcpy(hdr + 14, &dib, 4);
      int32_t bw = (int32_t)w, bh = -(int32_t)h; /* top-down */
      memcpy(hdr + 18, &bw, 4);
      memcpy(hdr + 22, &bh, 4);
      uint16_t planes = 1u, bpp = 32u;
      memcpy(hdr + 26, &planes, 2);
      memcpy(hdr + 28, &bpp, 2);
      memcpy(hdr + 34, &img_bytes, 4);
      fwrite(hdr, 1, 54, f);
      const uint8_t *base = (const uint8_t *)m.pData;
      for (uint32_t y = 0; y < h; y++) {
        fwrite(base + (size_t)y * (size_t)m.RowPitch, 1, (size_t)w * 4u, f);
      }
      fclose(f);
      ok = true;
    }
    ID3D11DeviceContext_Unmap(g_rd.ctx, (ID3D11Resource *)staging, 0);
  }
  SAFE_RELEASE(ID3D11Texture2D, staging);
  return ok;
}

void cf_d3d11_shutdown(void) {
  cf_d3d11_clear_resources();
  release_filter_pool();

  for (uint32_t i = 0; i < 3u; i++) {
    for (uint32_t j = 0; j < 2u; j++) {
      SAFE_RELEASE(ID3D11RasterizerState, g_rd.s3d_rs[i][j]);
    }
  }
  for (uint32_t i = 0; i < 8u; i++) {
    for (uint32_t j = 0; j < 2u; j++) {
      SAFE_RELEASE(ID3D11DepthStencilState, g_rd.s3d_ds[i][j]);
    }
  }
  for (uint32_t i = 0; i < 10u; i++) {
    for (uint32_t j = 0; j < 10u; j++) {
      SAFE_RELEASE(ID3D11BlendState, g_rd.s3d_bs[i][j]);
    }
  }
  SAFE_RELEASE(ID3D11Buffer, g_rd.s3d_vs_cb);
  SAFE_RELEASE(ID3D11Buffer, g_rd.s3d_fs_cb);
  if (g_rd.s3d_hcomp) {
    FreeLibrary(g_rd.s3d_hcomp);
    g_rd.s3d_hcomp = NULL;
    g_rd.s3d_compile_fn = NULL;
  }

  SAFE_RELEASE(ID3D11SamplerState, g_rd.samp_clamp);
  SAFE_RELEASE(ID3D11SamplerState, g_rd.samp_linear);
  SAFE_RELEASE(ID3D11DepthStencilState, g_rd.ds_disabled);
  SAFE_RELEASE(ID3D11DepthStencilState, g_rd.ds_pass1_invert);
  SAFE_RELEASE(ID3D11DepthStencilState, g_rd.ds_pass2_cover);
  SAFE_RELEASE(ID3D11DepthStencilState, g_rd.ds_clip_push);
  SAFE_RELEASE(ID3D11DepthStencilState, g_rd.ds_clip_pop);
  SAFE_RELEASE(ID3D11DepthStencilState, g_rd.ds_stroke);
  for (uint32_t i = 0; i < 15u; i++) {
    SAFE_RELEASE(ID3D11BlendState, g_rd.bs_blend[i]);
  }
  SAFE_RELEASE(ID3D11BlendState, g_rd.bs_opaque);
  SAFE_RELEASE(ID3D11BlendState, g_rd.bs_none);
  SAFE_RELEASE(ID3D11RasterizerState, g_rd.rs_nocull_scissor);
  SAFE_RELEASE(ID3D11RasterizerState, g_rd.rs_nocull);
  SAFE_RELEASE(ID3D11Buffer, g_rd.filter_cb);
  SAFE_RELEASE(ID3D11Buffer, g_rd.draw_cb);
  SAFE_RELEASE(ID3D11InputLayout, g_rd.il_stencil);
  SAFE_RELEASE(ID3D11InputLayout, g_rd.il_stroke);
  SAFE_RELEASE(ID3D11VertexShader, g_rd.vs_filt_full);
  SAFE_RELEASE(ID3D11VertexShader, g_rd.vs_filt_rect);
  SAFE_RELEASE(ID3D11PixelShader, g_rd.ps_filt_clear);
  SAFE_RELEASE(ID3D11PixelShader, g_rd.ps_filt_resolve_ms);
  SAFE_RELEASE(ID3D11PixelShader, g_rd.ps_filt_resolve_1x);
  SAFE_RELEASE(ID3D11PixelShader, g_rd.ps_filt_blur);
  SAFE_RELEASE(ID3D11PixelShader, g_rd.ps_filt_glow);
  SAFE_RELEASE(ID3D11PixelShader, g_rd.ps_filt_cmat);
  SAFE_RELEASE(ID3D11PixelShader, g_rd.ps_filt_conv);
  SAFE_RELEASE(ID3D11PixelShader, g_rd.ps_filt_disp);
  SAFE_RELEASE(ID3D11PixelShader, g_rd.ps_filt_grad);
  SAFE_RELEASE(ID3D11PixelShader, g_rd.ps_filt_comp);
  SAFE_RELEASE(ID3D11VertexShader, g_rd.vs_stencil);
  SAFE_RELEASE(ID3D11PixelShader, g_rd.ps_stencil);
  SAFE_RELEASE(ID3D11VertexShader, g_rd.vs_cover);
  SAFE_RELEASE(ID3D11PixelShader, g_rd.ps_cover);
  SAFE_RELEASE(ID3D11VertexShader, g_rd.vs_stroke);
  SAFE_RELEASE(ID3D11PixelShader, g_rd.ps_stroke);
  SAFE_RELEASE(ID3D11VertexShader, g_rd.vs_full);
  SAFE_RELEASE(ID3D11PixelShader, g_rd.ps_noop);
  SAFE_RELEASE(ID3D11RenderTargetView, g_rd.msaa_rtv);
  SAFE_RELEASE(ID3D11Texture2D, g_rd.msaa_rt);
  SAFE_RELEASE(ID3D11DepthStencilView, g_rd.msaa_dsv);
  SAFE_RELEASE(ID3D11Texture2D, g_rd.msaa_ds);
  SAFE_RELEASE(ID3D11Texture2D, g_rd.resolve_tex);
  SAFE_RELEASE(IDXGISwapChain, g_rd.swapchain);
  SAFE_RELEASE(ID3D11DeviceContext, g_rd.ctx);
  SAFE_RELEASE(ID3D11Device, g_rd.device);
  SAFE_RELEASE(IWICImagingFactory, g_rd.wic);
  if (g_rd.com_init) { CoUninitialize(); g_rd.com_init = false; }
}
