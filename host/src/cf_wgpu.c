/*
 * CleverFlash — Unified Native Desktop wgpu Renderer (`host/src/cf_wgpu.c`)
 *
 * Cross-platform C11 WebGPU (`wgpu-native` v29 `webgpu.h` + `wgpu.h`) backend
 * targeting DX12 / Vulkan on Windows, Metal on macOS, and Vulkan / GL on Linux:
 *   - 4x MSAA Loop-Blinn Stencil-Then-Cover (`rgba8unorm` + `depth24plus-stencil8`)
 *   - Formally verified 8-bit hardware stencil protocol + 126-level `clipDepth`
 *   - Solid, Linear/Radial/Focal Gradients (16 stops + Pad/Reflect/Repeat),
 *     Bitmap fills (RGBA8 + WIC/ImageIO/libjpeg + JPEG3 unpremul alpha), CXFORM
 *   - All 14 Flash BlendModes (`CMD_SET_BLEND = 9`)
 *   - Nested GPU Filter Groups (`CMD_FILTER_BEGIN = 10` / `CMD_FILTER_END = 11`):
 *     DropShadow, Blur, Glow, Bevel, 4x5 ColorMatrix (+ direct single-draw fast-path),
 *     Convolution (<= 5x5), DisplacementMap, GradientGlow, GradientBevel,
 *     scissored dirty-rects & cross-frame static GPU filter texture cache
 *   - Live Stage3D AGAL v1/v2 -> WGSL (`CMD_STAGE3D_STREAM = 12` / `CF3D` v2)
 *   - Single 4 MiB per-frame dynamic uniform ring buffer + synchronous BMP capture
 */

#if defined(_WIN32)
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wincodec.h>
#elif defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#elif defined(__linux__) && defined(CF_HAVE_LIBJPEG)
#include <stdio.h>
#include <jpeglib.h>
#endif

#include "cf_host.h"
#include "../shaders/flash_wgsl.h"

#include <webgpu/webgpu.h>
#include <webgpu/wgpu.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WG_MAX_RES                  65536u
#define WG_MAX_FILTER_DEPTH         4u
#define WG_MAX_FILTERS_PER_GROUP    8u
#define WG_FILTER_CACHE_SLOTS       64u
#define WG_FILTER_CACHE_MAX_BYTES   (32u * 1024u * 1024u)
#define WG_FILTER_CACHE_MAX_ENTRY   (4u * 1024u * 1024u)
#define WG_FILTER_CACHE_TTL_FRAMES  90u
#define WG_SEEN_HASH_RING           64u
#define WG_UNI_CAP                  (4u * 1024u * 1024u)
#define WG_SAMPLE_COUNT             4u
#define WG_S3D_MAX_PIPES            256u
#define WG_S3D_MAX_SAMPLERS         128u

#define WG_SAFE_REL(fn, ptr) do { if (ptr) { fn(ptr); (ptr) = NULL; } } while (0)

static inline WGPUStringView wg_sv(const char *s) {
  WGPUStringView v;
  v.data = s;
  v.length = s ? strlen(s) : 0u;
  return v;
}

static inline WGPUStringView wg_svn(const char *s, size_t n) {
  WGPUStringView v;
  v.data = s;
  v.length = n;
  return v;
}

static inline uint32_t wg_align_up(uint32_t n, uint32_t align) {
  return (n + align - 1u) & ~(align - 1u);
}

static inline uint8_t wg_unpremul_u8(uint8_t c, uint8_t a) {
  if (a == 0u) return 0u;
  if (a == 255u) return c;
  uint32_t v = ((uint32_t)c * 255u + ((uint32_t)a >> 1u)) / (uint32_t)a;
  return (v > 255u) ? 255u : (uint8_t)v;
}

/* ---- Binary Reader Helper -------------------------------------------------- */

typedef struct {
  const uint8_t *p;
  size_t len;
  size_t pos;
} WgRd;

static inline bool wg_has(const WgRd *r, size_t n) {
  return r->pos <= r->len && n <= (r->len - r->pos);
}
static inline uint8_t wg_u8(WgRd *r) {
  return wg_has(r, 1u) ? r->p[r->pos++] : 0u;
}
static inline uint16_t wg_u16(WgRd *r) {
  if (!wg_has(r, 2u)) { r->pos = r->len; return 0u; }
  uint16_t v = (uint16_t)r->p[r->pos] | ((uint16_t)r->p[r->pos + 1] << 8);
  r->pos += 2u;
  return v;
}
static inline uint32_t wg_u32(WgRd *r) {
  if (!wg_has(r, 4u)) { r->pos = r->len; return 0u; }
  uint32_t v = (uint32_t)r->p[r->pos]
             | ((uint32_t)r->p[r->pos + 1] << 8)
             | ((uint32_t)r->p[r->pos + 2] << 16)
             | ((uint32_t)r->p[r->pos + 3] << 24);
  r->pos += 4u;
  return v;
}
static inline int32_t wg_i32(WgRd *r) {
  uint32_t u = wg_u32(r);
  int32_t s = 0;
  memcpy(&s, &u, sizeof(s));
  return s;
}
static inline float wg_f32(WgRd *r) {
  uint32_t u = wg_u32(r);
  float f = 0.0f;
  memcpy(&f, &u, sizeof(f));
  return f;
}

/* ---- 2D Shape & Texture Resource Structures -------------------------------- */

typedef struct {
  uint8_t    fill_kind;
  uint8_t    spread_mode;
  uint8_t    bmp_clip;
  uint8_t    stop_cnt;
  float      solid[4];
  float      inv_mat[6];
  float      focal;
  uint16_t   bmp_id;
  float      grad_colors[64];
  float      grad_ratios[16];
  float      bbox[4];
  uint32_t   tri_cnt;
  uint32_t   vb_off;
  uint32_t   vb_size;
} WgFillBatch;

typedef struct {
  float      col[4];
  uint32_t   tri_cnt;
  uint32_t   vb_off;
  uint32_t   vb_size;
} WgStrokeBatch;

typedef struct {
  WgFillBatch   *fills;
  uint16_t       fill_cnt;
  WgStrokeBatch *strokes;
  uint16_t       stroke_cnt;
} WgLayer;

typedef struct {
  bool       used;
  uint32_t   ver;
  float      min_x, min_y, max_x, max_y;
  WgLayer   *layers;
  uint16_t   layer_cnt;
  uint16_t  *bmp_ids;
  uint16_t   bmp_cnt;
  WGPUBuffer vb;
} WgShape;

typedef struct {
  bool            used;
  uint32_t        ver;
  uint32_t        w, h;
  WGPUTexture     tex;
  WGPUTextureView view;
  WGPUBindGroup   bg_repeat;
  WGPUBindGroup   bg_clamp;
} WgTex;

typedef struct {
  WGPUTexture     color_tex;
  WGPUTextureView color_view;
  WGPUTexture     ds_tex;
  WGPUTextureView ds_view;
} WgFilterMsaaSlot;

typedef struct {
  WGPUTexture     tex;
  WGPUTextureView view;
  WGPUBindGroup   bg;
} WgFilterPpSlot;

typedef struct {
  int32_t x, y, w, h;
} WgRect;

typedef struct {
  bool            used;
  uint64_t        hash;
  uint32_t        stream_len;
  WGPUTexture     tex;
  WGPUBindGroup   bg;
  WgRect          rect;
  uint8_t         comp_mode;
  uint8_t         parent_clip_lvl;
  uint32_t        bytes;
  uint32_t        last_frame;
} WgFilterCacheEntry;

/* ---- Stage3D Resource Structures (`CF3D` v2) ------------------------------- */

typedef struct {
  bool       alive;
  uint32_t   num_verts;
  uint32_t   data32_per_vert;
  uint32_t   byte_size;
  uint32_t   last_used_frame;
  WGPUBuffer buf;
} WgS3dVb;

typedef struct {
  bool       alive;
  uint32_t   num_indices;
  uint32_t   byte_size;
  uint32_t   last_used_frame;
  WGPUBuffer buf;
} WgS3dIb;

typedef struct {
  bool            alive;
  uint32_t        w, h;
  uint8_t         format;
  uint32_t        ver;
  WGPUTexture     tex;
  WGPUTextureView view;
} WgS3dTex;

typedef struct {
  uint8_t slot;
  uint8_t dim;
  uint8_t wrap;
  uint8_t filter;
  uint8_t mipmap;
} WgS3dSamplerMeta;

typedef struct {
  bool              alive;
  uint32_t          ver;
  uint32_t          used_attrs_mask;
  uint32_t          used_samplers_mask;
  uint8_t           sampler_cnt;
  WgS3dSamplerMeta  samplers[16];
  WGPUShaderModule  vs_mod;
  WGPUShaderModule  fs_mod;
  WGPUBindGroupLayout bgl_tex;
  WGPUPipelineLayout  pipe_layout;
  uint64_t          last_tex_hash;
  WGPUBindGroup     last_tex_bg;
} WgS3dProg;

typedef struct {
  bool               used;
  uint64_t           key_hash;
  uint32_t           prog_ver;
  WGPURenderPipeline pipe;
} WgS3dPipeEntry;

typedef struct {
  bool        used;
  uint32_t    key;
  WGPUSampler sampler;
} WgS3dSamplerEntry;

/* ---- Global Renderer State ------------------------------------------------- */

typedef struct {
  bool                initialized;
  uint32_t            w, h;
  uint32_t            uni_align;
  uint32_t            solid_stride;
  uint32_t            full_stride;
  uint32_t            post_stride;
  uint32_t            s3d_vc_stride;
  uint32_t            s3d_fc_stride;

  char                backend_label[64];
  WGPUInstance        instance;
  WGPUSurface         surface;
  WGPUAdapter         adapter;
  WGPUDevice          device;
  WGPUQueue           queue;
  WGPUTextureFormat   surface_format;
  WGPUCompositeAlphaMode surface_alpha;
  WGPUPresentMode     surface_present;
  bool                surface_configured;

  /* Dynamic uniform ring buffer */
  uint8_t            *uni_staging;
  WGPUBuffer          uni_buf;
  uint32_t            uni_offset;

  /* Core WGSL shader modules */
  WGPUShaderModule    mod_solid;
  WGPUShaderModule    mod_cover_full;
  WGPUShaderModule    mod_post1;
  WGPUShaderModule    mod_post2;

  /* Bind group layouts & pipeline layouts */
  WGPUBindGroupLayout bgl_dyn_uni;
  WGPUBindGroupLayout bgl_tex1;
  WGPUBindGroupLayout bgl_tex2;
  WGPUBindGroupLayout bgl_s3d_consts;
  WGPUPipelineLayout  pl_solid;
  WGPUPipelineLayout  pl_tex1;
  WGPUPipelineLayout  pl_tex2;
  WGPUPipelineLayout  pl_s3d_notex;

  /* Persistent uniform bind groups */
  WGPUBindGroup       bg_solid_uni;
  WGPUBindGroup       bg_full_uni;
  WGPUBindGroup       bg_post_uni;
  WGPUBindGroup       bg_s3d_consts;

  /* Shared samplers & 1x1 dummy texture */
  WGPUSampler         samp_lin_clamp;
  WGPUSampler         samp_lin_repeat;
  WGPUSampler         samp_near_clamp;
  WGPUTexture         dummy_tex;
  WGPUTextureView     dummy_view;
  WGPUBindGroup       dummy_bg;

  /* Core pipelines + lazy 2D draw pipelines [kind 0..4][blend 0..14][clip 0..1] */
  WGPURenderPipeline  pipe_stencil;
  WGPURenderPipeline  pipe_mask_push;
  WGPURenderPipeline  pipe_clip_pop;
  WGPURenderPipeline  pipe_clear_color;
  WGPURenderPipeline  pipe_blur;
  WGPURenderPipeline  pipe_color_matrix;
  WGPURenderPipeline  pipe_convolution;
  WGPURenderPipeline  pipe_glow_shadow;
  WGPURenderPipeline  pipe_displacement;
  WGPURenderPipeline  pipe_gradient_filter;
  WGPURenderPipeline  pipe_present;
  WGPURenderPipeline  draw_pipes[5][15][2];

  /* Main MSAA render target */
  uint32_t            fbo_w, fbo_h;
  WGPUTexture         msaa_color_tex;
  WGPUTextureView     msaa_color_view;
  WGPUTexture         msaa_resolve_tex;
  WGPUTextureView     msaa_resolve_view;
  WGPUBindGroup       msaa_resolve_bg;
  WGPUTexture         msaa_ds_tex;
  WGPUTextureView     msaa_ds_view;

  /* Filter pool */
  uint32_t            fpool_w, fpool_h;
  WgFilterMsaaSlot    filter_msaa[WG_MAX_FILTER_DEPTH];
  WgFilterPpSlot      filter_pp[3];
  WGPUBindGroup       pair_bg[3][3];
  bool                fpool_ready;

  /* Static GPU filter cache (2-hit admission avoids animated filter churn) */
  WgFilterCacheEntry  fcache[WG_FILTER_CACHE_SLOTS];
  uint32_t            fcache_bytes;
  uint64_t            fcache_seen_hash[WG_SEEN_HASH_RING];
  uint32_t            fcache_seen_len[WG_SEEN_HASH_RING];
  uint32_t            fcache_seen_cursor;
  uint32_t            resource_ver;
  uint32_t            frame_no;
  WGPUSubmissionIndex last_sub_idx;
  bool                has_last_sub;

  /* 2D resource tables */
  WgShape             shapes[WG_MAX_RES];
  WgTex               textures[WG_MAX_RES];

  /* Stage3D resource arenas */
  WgS3dVb            *s3d_vbs;
  uint32_t            s3d_vb_cap;
  WgS3dIb            *s3d_ibs;
  uint32_t            s3d_ib_cap;
  WgS3dTex           *s3d_texs;
  uint32_t            s3d_tex_cap;
  WgS3dProg          *s3d_progs;
  uint32_t            s3d_prog_cap;
  WgS3dPipeEntry      s3d_pipes[WG_S3D_MAX_PIPES];
  uint32_t            s3d_pipe_cursor;
  WgS3dSamplerEntry   s3d_samplers[WG_S3D_MAX_SAMPLERS];
  WGPUBuffer          s3d_dummy_vb;
  WGPUTexture         s3d_dummy_cube_tex;
  WGPUTextureView     s3d_dummy_cube_view;
  WGPUTexture         s3d_dummy_3d_tex;
  WGPUTextureView     s3d_dummy_3d_view;

  /* Deferred release queue for buffers/textures replaced mid-frame */
  WGPUBuffer         *defer_bufs;
  uint32_t            defer_buf_cnt, defer_buf_cap;
  WGPUTexture        *defer_texs;
  uint32_t            defer_tex_cnt, defer_tex_cap;
  WGPUTextureView    *defer_views;
  uint32_t            defer_view_cnt, defer_view_cap;

#if defined(_WIN32)
  IWICImagingFactory *wic;
  bool                com_inited;
#endif
} WgState;

static WgState g_wg;

#if defined(_WIN32)
static const GUID kWgCLSID_WICImagingFactory = {
  0xcacaf262, 0x9370, 0x4615, { 0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a }
};
static const GUID kWgIID_IWICImagingFactory = {
  0xec5ec8a9, 0xc395, 0x4314, { 0x9c, 0x77, 0x54, 0xd7, 0xa9, 0x35, 0xff, 0x70 }
};
static const GUID kWgGUID_WICPixelFormat32bppRGBA = {
  0xf5c7ad2d, 0x6a8d, 0x43dd, { 0xa7, 0xa8, 0xa2, 0x99, 0x35, 0x26, 0x1a, 0xe9 }
};
#endif

static void defer_release_buf(WGPUBuffer b) {
  if (!b) return;
  if (g_wg.defer_buf_cnt >= g_wg.defer_buf_cap) {
    uint32_t nc = g_wg.defer_buf_cap ? (g_wg.defer_buf_cap * 2u) : 32u;
    WGPUBuffer *nb = (WGPUBuffer *)realloc(g_wg.defer_bufs, (size_t)nc * sizeof(WGPUBuffer));
    if (!nb) { wgpuBufferRelease(b); return; }
    g_wg.defer_bufs = nb;
    g_wg.defer_buf_cap = nc;
  }
  g_wg.defer_bufs[g_wg.defer_buf_cnt++] = b;
}

static void defer_release_tex(WGPUTexture t, WGPUTextureView v) {
  if (v) {
    if (g_wg.defer_view_cnt >= g_wg.defer_view_cap) {
      uint32_t nc = g_wg.defer_view_cap ? (g_wg.defer_view_cap * 2u) : 32u;
      WGPUTextureView *nv = (WGPUTextureView *)realloc(g_wg.defer_views, (size_t)nc * sizeof(WGPUTextureView));
      if (!nv) { wgpuTextureViewRelease(v); }
      else { g_wg.defer_views = nv; g_wg.defer_view_cap = nc; g_wg.defer_views[g_wg.defer_view_cnt++] = v; }
    } else {
      g_wg.defer_views[g_wg.defer_view_cnt++] = v;
    }
  }
  if (t) {
    if (g_wg.defer_tex_cnt >= g_wg.defer_tex_cap) {
      uint32_t nc = g_wg.defer_tex_cap ? (g_wg.defer_tex_cap * 2u) : 32u;
      WGPUTexture *nt = (WGPUTexture *)realloc(g_wg.defer_texs, (size_t)nc * sizeof(WGPUTexture));
      if (!nt) { wgpuTextureRelease(t); }
      else { g_wg.defer_texs = nt; g_wg.defer_tex_cap = nc; g_wg.defer_texs[g_wg.defer_tex_cnt++] = t; }
    } else {
      g_wg.defer_texs[g_wg.defer_tex_cnt++] = t;
    }
  }
}

static void flush_deferred_releases(void) {
  for (uint32_t i = 0u; i < g_wg.defer_buf_cnt; i++) {
    wgpuBufferDestroy(g_wg.defer_bufs[i]);
    wgpuBufferRelease(g_wg.defer_bufs[i]);
  }
  g_wg.defer_buf_cnt = 0u;
  for (uint32_t i = 0u; i < g_wg.defer_view_cnt; i++) {
    wgpuTextureViewRelease(g_wg.defer_views[i]);
  }
  g_wg.defer_view_cnt = 0u;
  for (uint32_t i = 0u; i < g_wg.defer_tex_cnt; i++) {
    wgpuTextureDestroy(g_wg.defer_texs[i]);
    wgpuTextureRelease(g_wg.defer_texs[i]);
  }
  g_wg.defer_tex_cnt = 0u;
}

/* ---- wgpu Callbacks & Error Logging ---------------------------------------- */

typedef struct {
  WGPUAdapter adapter;
  bool        done;
} WgAdapterReq;

static void on_request_adapter(WGPURequestAdapterStatus st, WGPUAdapter adapter,
                               WGPUStringView msg, void *u1, void *u2) {
  (void)u2;
  WgAdapterReq *req = (WgAdapterReq *)u1;
  if (st == WGPURequestAdapterStatus_Success) {
    req->adapter = adapter;
  } else if (msg.data && msg.length > 0u) {
    fprintf(stderr, "[CleverFlash wgpu] adapter request failed: %.*s\n", (int)msg.length, msg.data);
  }
  req->done = true;
}

typedef struct {
  WGPUDevice device;
  bool       done;
} WgDeviceReq;

static void on_request_device(WGPURequestDeviceStatus st, WGPUDevice device,
                              WGPUStringView msg, void *u1, void *u2) {
  (void)u2;
  WgDeviceReq *req = (WgDeviceReq *)u1;
  if (st == WGPURequestDeviceStatus_Success) {
    req->device = device;
  } else if (msg.data && msg.length > 0u) {
    fprintf(stderr, "[CleverFlash wgpu] device request failed: %.*s\n", (int)msg.length, msg.data);
  }
  req->done = true;
}

static void on_uncaptured_error(WGPUDevice const *device, WGPUErrorType type,
                                WGPUStringView msg, void *u1, void *u2) {
  (void)device; (void)u1; (void)u2;
  fprintf(stderr, "[CleverFlash wgpu error #%u] %.*s\n",
          (unsigned)type, (int)msg.length, msg.data ? msg.data : "");
}

typedef struct {
  WGPUMapAsyncStatus status;
  bool               done;
} WgMapReq;

static void on_buffer_map(WGPUMapAsyncStatus st, WGPUStringView msg, void *u1, void *u2) {
  (void)msg; (void)u2;
  WgMapReq *req = (WgMapReq *)u1;
  req->status = st;
  req->done = true;
}

static const char *backend_type_name(WGPUBackendType bt) {
  switch (bt) {
    case WGPUBackendType_D3D12:    return "wgpu/DX12";
    case WGPUBackendType_D3D11:    return "wgpu/DX11";
    case WGPUBackendType_Metal:    return "wgpu/Metal";
    case WGPUBackendType_Vulkan:   return "wgpu/Vulkan";
    case WGPUBackendType_OpenGL:   return "wgpu/GL";
    case WGPUBackendType_OpenGLES: return "wgpu/GLES";
    default:                       return "wgpu";
  }
}

/* ---- Blend / Compare / Format Mappers -------------------------------------- */

static WGPUBlendState wg_flash_blend(uint8_t mode) {
  WGPUBlendState bs = WGPU_BLEND_STATE_INIT;
  bs.alpha.operation = WGPUBlendOperation_Add;
  bs.alpha.srcFactor = WGPUBlendFactor_One;
  bs.alpha.dstFactor = WGPUBlendFactor_OneMinusSrcAlpha;
  bs.color.operation = WGPUBlendOperation_Add;

  switch (mode) {
    case 3: /* MULTIPLY */
      bs.color.srcFactor = WGPUBlendFactor_Dst;
      bs.color.dstFactor = WGPUBlendFactor_OneMinusSrcAlpha;
      break;
    case 4:  /* SCREEN */
    case 14: /* HARDLIGHT */
      bs.color.srcFactor = WGPUBlendFactor_One;
      bs.color.dstFactor = WGPUBlendFactor_OneMinusSrc;
      break;
    case 5: /* LIGHTEN */
      bs.color.operation = WGPUBlendOperation_Max;
      bs.color.srcFactor = WGPUBlendFactor_One;
      bs.color.dstFactor = WGPUBlendFactor_One;
      break;
    case 6: /* DARKEN */
      bs.color.operation = WGPUBlendOperation_Min;
      bs.color.srcFactor = WGPUBlendFactor_One;
      bs.color.dstFactor = WGPUBlendFactor_One;
      break;
    case 7: /* DIFFERENCE */
      bs.color.srcFactor = WGPUBlendFactor_OneMinusDst;
      bs.color.dstFactor = WGPUBlendFactor_OneMinusSrc;
      break;
    case 8: /* ADD */
      bs.color.srcFactor = WGPUBlendFactor_One;
      bs.color.dstFactor = WGPUBlendFactor_One;
      break;
    case 9: /* SUBTRACT */
      bs.color.operation = WGPUBlendOperation_ReverseSubtract;
      bs.color.srcFactor = WGPUBlendFactor_One;
      bs.color.dstFactor = WGPUBlendFactor_One;
      break;
    case 10: /* INVERT */
      bs.color.srcFactor = WGPUBlendFactor_OneMinusDst;
      bs.color.dstFactor = WGPUBlendFactor_OneMinusSrcAlpha;
      break;
    case 11: /* ALPHA */
      bs.color.srcFactor = WGPUBlendFactor_Zero;
      bs.color.dstFactor = WGPUBlendFactor_SrcAlpha;
      bs.alpha.srcFactor = WGPUBlendFactor_Zero;
      bs.alpha.dstFactor = WGPUBlendFactor_SrcAlpha;
      break;
    case 12: /* ERASE */
      bs.color.srcFactor = WGPUBlendFactor_Zero;
      bs.color.dstFactor = WGPUBlendFactor_OneMinusSrcAlpha;
      bs.alpha.srcFactor = WGPUBlendFactor_Zero;
      bs.alpha.dstFactor = WGPUBlendFactor_OneMinusSrcAlpha;
      break;
    case 13: /* OVERLAY */
      bs.color.srcFactor = WGPUBlendFactor_Dst;
      bs.color.dstFactor = WGPUBlendFactor_One;
      break;
    default: /* NORMAL / LAYER */
      bs.color.srcFactor = WGPUBlendFactor_One;
      bs.color.dstFactor = WGPUBlendFactor_OneMinusSrcAlpha;
      break;
  }
  return bs;
}

static WGPUCompareFunction map_s3d_compare(uint8_t cmp) {
  switch (cmp) {
    case 0: return WGPUCompareFunction_Always;
    case 1: return WGPUCompareFunction_Equal;
    case 2: return WGPUCompareFunction_Greater;
    case 3: return WGPUCompareFunction_GreaterEqual;
    case 4: return WGPUCompareFunction_Less;
    case 5: return WGPUCompareFunction_LessEqual;
    case 6: return WGPUCompareFunction_Never;
    case 7: return WGPUCompareFunction_NotEqual;
    default: return WGPUCompareFunction_Less;
  }
}

static WGPUBlendFactor map_s3d_blend_color(uint8_t b) {
  switch (b) {
    case 0: return WGPUBlendFactor_One;
    case 1: return WGPUBlendFactor_Zero;
    case 2: return WGPUBlendFactor_SrcAlpha;
    case 3: return WGPUBlendFactor_Src;
    case 4: return WGPUBlendFactor_DstAlpha;
    case 5: return WGPUBlendFactor_Dst;
    case 6: return WGPUBlendFactor_OneMinusSrcAlpha;
    case 7: return WGPUBlendFactor_OneMinusSrc;
    case 8: return WGPUBlendFactor_OneMinusDstAlpha;
    case 9: return WGPUBlendFactor_OneMinusDst;
    default: return WGPUBlendFactor_One;
  }
}

static WGPUBlendFactor map_s3d_blend_alpha(uint8_t b) {
  switch (b) {
    case 0: return WGPUBlendFactor_One;
    case 1: return WGPUBlendFactor_Zero;
    case 2: case 3: return WGPUBlendFactor_SrcAlpha;
    case 4: case 5: return WGPUBlendFactor_DstAlpha;
    case 6: case 7: return WGPUBlendFactor_OneMinusSrcAlpha;
    case 8: case 9: return WGPUBlendFactor_OneMinusDstAlpha;
    default: return WGPUBlendFactor_One;
  }
}

static WGPUVertexFormat map_s3d_vbfmt(uint8_t fmt) {
  switch (fmt) {
    case 0: return WGPUVertexFormat_Float32;
    case 1: return WGPUVertexFormat_Float32x2;
    case 2: return WGPUVertexFormat_Float32x3;
    case 3: return WGPUVertexFormat_Float32x4;
    case 4: return WGPUVertexFormat_Unorm8x4;
    default: return WGPUVertexFormat_Float32x4;
  }
}

/* ---- Shader & Pipeline Creation Helpers ------------------------------------ */

static WGPUShaderModule create_wgsl_module(const char *label, const char *code, size_t len) {
  WGPUShaderSourceWGSL wgsl = WGPU_SHADER_SOURCE_WGSL_INIT;
  wgsl.code = wg_svn(code, len);
  WGPUShaderModuleDescriptor md = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
  md.nextInChain = &wgsl.chain;
  md.label = wg_sv(label);
  return wgpuDeviceCreateShaderModule(g_wg.device, &md);
}

static WGPURenderPipeline create_present_pipeline(WGPUTextureFormat fmt) {
  WGPUColorTargetState target = WGPU_COLOR_TARGET_STATE_INIT;
  target.format = fmt;
  target.writeMask = WGPUColorWriteMask_All;

  WGPUFragmentState frag = WGPU_FRAGMENT_STATE_INIT;
  frag.module = g_wg.mod_post1;
  frag.entryPoint = wg_sv("fs_present");
  frag.targetCount = 1u;
  frag.targets = &target;

  WGPURenderPipelineDescriptor pd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
  pd.label = wg_sv("cf_present");
  pd.layout = g_wg.pl_tex1;
  pd.vertex.module = g_wg.mod_post1;
  pd.vertex.entryPoint = wg_sv("vs_post");
  pd.primitive.topology = WGPUPrimitiveTopology_TriangleList;
  pd.primitive.cullMode = WGPUCullMode_None;
  pd.multisample.count = 1u;
  pd.fragment = &frag;
  return wgpuDeviceCreateRenderPipeline(g_wg.device, &pd);
}

static WGPURenderPipeline create_post_pipeline(const char *label, WGPUShaderModule mod,
                                               const char *fs_entry, WGPUPipelineLayout pl) {
  WGPUColorTargetState target = WGPU_COLOR_TARGET_STATE_INIT;
  target.format = WGPUTextureFormat_RGBA8Unorm;
  target.writeMask = WGPUColorWriteMask_All;

  WGPUFragmentState frag = WGPU_FRAGMENT_STATE_INIT;
  frag.module = mod;
  frag.entryPoint = wg_sv(fs_entry);
  frag.targetCount = 1u;
  frag.targets = &target;

  WGPURenderPipelineDescriptor pd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
  pd.label = wg_sv(label);
  pd.layout = pl;
  pd.vertex.module = mod;
  pd.vertex.entryPoint = wg_sv("vs_post");
  pd.primitive.topology = WGPUPrimitiveTopology_TriangleList;
  pd.primitive.cullMode = WGPUCullMode_None;
  pd.multisample.count = 1u;
  pd.fragment = &frag;
  return wgpuDeviceCreateRenderPipeline(g_wg.device, &pd);
}

static bool init_core_pipelines(void) {
  /* 1. Loop-Blinn Stencil Invert (bit 0) */
  {
    WGPUVertexAttribute attr = WGPU_VERTEX_ATTRIBUTE_INIT;
    attr.format = WGPUVertexFormat_Float32x4;
    attr.offset = 0u;
    attr.shaderLocation = 0u;
    WGPUVertexBufferLayout vbl = WGPU_VERTEX_BUFFER_LAYOUT_INIT;
    vbl.stepMode = WGPUVertexStepMode_Vertex;
    vbl.arrayStride = 16u;
    vbl.attributeCount = 1u;
    vbl.attributes = &attr;

    WGPUColorTargetState target = WGPU_COLOR_TARGET_STATE_INIT;
    target.format = WGPUTextureFormat_RGBA8Unorm;
    target.writeMask = WGPUColorWriteMask_None;

    WGPUFragmentState frag = WGPU_FRAGMENT_STATE_INIT;
    frag.module = g_wg.mod_solid;
    frag.entryPoint = wg_sv("fs_stencil");
    frag.targetCount = 1u;
    frag.targets = &target;

    WGPUDepthStencilState ds = WGPU_DEPTH_STENCIL_STATE_INIT;
    ds.format = WGPUTextureFormat_Depth24PlusStencil8;
    ds.depthWriteEnabled = WGPUOptionalBool_False;
    ds.depthCompare = WGPUCompareFunction_Always;
    ds.stencilFront.compare = WGPUCompareFunction_Equal;
    ds.stencilFront.failOp = WGPUStencilOperation_Keep;
    ds.stencilFront.depthFailOp = WGPUStencilOperation_Keep;
    ds.stencilFront.passOp = WGPUStencilOperation_Invert;
    ds.stencilBack = ds.stencilFront;
    ds.stencilReadMask = 0xFEu;
    ds.stencilWriteMask = 0x01u;

    WGPURenderPipelineDescriptor pd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    pd.label = wg_sv("cf_stencil");
    pd.layout = g_wg.pl_solid;
    pd.vertex.module = g_wg.mod_solid;
    pd.vertex.entryPoint = wg_sv("vs_stencil");
    pd.vertex.bufferCount = 1u;
    pd.vertex.buffers = &vbl;
    pd.primitive.topology = WGPUPrimitiveTopology_TriangleList;
    pd.primitive.cullMode = WGPUCullMode_None;
    pd.depthStencil = &ds;
    pd.multisample.count = WG_SAMPLE_COUNT;
    pd.fragment = &frag;
    g_wg.pipe_stencil = wgpuDeviceCreateRenderPipeline(g_wg.device, &pd);
  }

  /* 2. Atomic Mask Push (IncrementClamp on bit0 == 1) */
  {
    WGPUColorTargetState target = WGPU_COLOR_TARGET_STATE_INIT;
    target.format = WGPUTextureFormat_RGBA8Unorm;
    target.writeMask = WGPUColorWriteMask_None;

    WGPUFragmentState frag = WGPU_FRAGMENT_STATE_INIT;
    frag.module = g_wg.mod_solid;
    frag.entryPoint = wg_sv("fs_noop");
    frag.targetCount = 1u;
    frag.targets = &target;

    WGPUDepthStencilState ds = WGPU_DEPTH_STENCIL_STATE_INIT;
    ds.format = WGPUTextureFormat_Depth24PlusStencil8;
    ds.depthWriteEnabled = WGPUOptionalBool_False;
    ds.depthCompare = WGPUCompareFunction_Always;
    ds.stencilFront.compare = WGPUCompareFunction_Equal;
    ds.stencilFront.failOp = WGPUStencilOperation_Keep;
    ds.stencilFront.depthFailOp = WGPUStencilOperation_Keep;
    ds.stencilFront.passOp = WGPUStencilOperation_IncrementClamp;
    ds.stencilBack = ds.stencilFront;
    ds.stencilReadMask = 0xFFu;
    ds.stencilWriteMask = 0xFFu;

    WGPURenderPipelineDescriptor pd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    pd.label = wg_sv("cf_mask_push");
    pd.layout = g_wg.pl_solid;
    pd.vertex.module = g_wg.mod_solid;
    pd.vertex.entryPoint = wg_sv("vs_cover_solid");
    pd.primitive.topology = WGPUPrimitiveTopology_TriangleList;
    pd.primitive.cullMode = WGPUCullMode_None;
    pd.depthStencil = &ds;
    pd.multisample.count = WG_SAMPLE_COUNT;
    pd.fragment = &frag;
    g_wg.pipe_mask_push = wgpuDeviceCreateRenderPipeline(g_wg.device, &pd);
  }

  /* 3. Clip Pop (Replace wherever ref < stencil) */
  {
    WGPUColorTargetState target = WGPU_COLOR_TARGET_STATE_INIT;
    target.format = WGPUTextureFormat_RGBA8Unorm;
    target.writeMask = WGPUColorWriteMask_None;

    WGPUFragmentState frag = WGPU_FRAGMENT_STATE_INIT;
    frag.module = g_wg.mod_solid;
    frag.entryPoint = wg_sv("fs_noop");
    frag.targetCount = 1u;
    frag.targets = &target;

    WGPUDepthStencilState ds = WGPU_DEPTH_STENCIL_STATE_INIT;
    ds.format = WGPUTextureFormat_Depth24PlusStencil8;
    ds.depthWriteEnabled = WGPUOptionalBool_False;
    ds.depthCompare = WGPUCompareFunction_Always;
    ds.stencilFront.compare = WGPUCompareFunction_Less;
    ds.stencilFront.failOp = WGPUStencilOperation_Keep;
    ds.stencilFront.depthFailOp = WGPUStencilOperation_Keep;
    ds.stencilFront.passOp = WGPUStencilOperation_Replace;
    ds.stencilBack = ds.stencilFront;
    ds.stencilReadMask = 0xFEu;
    ds.stencilWriteMask = 0xFFu;

    WGPURenderPipelineDescriptor pd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    pd.label = wg_sv("cf_clip_pop");
    pd.layout = g_wg.pl_solid;
    pd.vertex.module = g_wg.mod_solid;
    pd.vertex.entryPoint = wg_sv("vs_full");
    pd.primitive.topology = WGPUPrimitiveTopology_TriangleList;
    pd.primitive.cullMode = WGPUCullMode_None;
    pd.depthStencil = &ds;
    pd.multisample.count = WG_SAMPLE_COUNT;
    pd.fragment = &frag;
    g_wg.pipe_clip_pop = wgpuDeviceCreateRenderPipeline(g_wg.device, &pd);
  }

  /* 4. Mid-pass viewport clear color */
  {
    WGPUColorTargetState target = WGPU_COLOR_TARGET_STATE_INIT;
    target.format = WGPUTextureFormat_RGBA8Unorm;
    target.writeMask = WGPUColorWriteMask_All;

    WGPUFragmentState frag = WGPU_FRAGMENT_STATE_INIT;
    frag.module = g_wg.mod_solid;
    frag.entryPoint = wg_sv("fs_clear_color");
    frag.targetCount = 1u;
    frag.targets = &target;

    WGPUDepthStencilState ds = WGPU_DEPTH_STENCIL_STATE_INIT;
    ds.format = WGPUTextureFormat_Depth24PlusStencil8;
    ds.depthWriteEnabled = WGPUOptionalBool_False;
    ds.depthCompare = WGPUCompareFunction_Always;
    ds.stencilReadMask = 0u;
    ds.stencilWriteMask = 0u;

    WGPURenderPipelineDescriptor pd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    pd.label = wg_sv("cf_clear_color");
    pd.layout = g_wg.pl_solid;
    pd.vertex.module = g_wg.mod_solid;
    pd.vertex.entryPoint = wg_sv("vs_full");
    pd.primitive.topology = WGPUPrimitiveTopology_TriangleList;
    pd.primitive.cullMode = WGPUCullMode_None;
    pd.depthStencil = &ds;
    pd.multisample.count = WG_SAMPLE_COUNT;
    pd.fragment = &frag;
    g_wg.pipe_clear_color = wgpuDeviceCreateRenderPipeline(g_wg.device, &pd);
  }

  /* 5. Post-process filter pipelines */
  g_wg.pipe_blur            = create_post_pipeline("cf_blur",     g_wg.mod_post1, "fs_blur",            g_wg.pl_tex1);
  g_wg.pipe_color_matrix    = create_post_pipeline("cf_cm",       g_wg.mod_post1, "fs_color_matrix",    g_wg.pl_tex1);
  g_wg.pipe_convolution     = create_post_pipeline("cf_conv",     g_wg.mod_post1, "fs_convolution",     g_wg.pl_tex1);
  g_wg.pipe_glow_shadow     = create_post_pipeline("cf_glow",     g_wg.mod_post2, "fs_glow_shadow",     g_wg.pl_tex2);
  g_wg.pipe_displacement    = create_post_pipeline("cf_disp",     g_wg.mod_post2, "fs_displacement",    g_wg.pl_tex2);
  g_wg.pipe_gradient_filter = create_post_pipeline("cf_gradflt",  g_wg.mod_post2, "fs_gradient_filter", g_wg.pl_tex2);
  g_wg.pipe_present         = create_present_pipeline(g_wg.surface_format);

  return g_wg.pipe_stencil && g_wg.pipe_mask_push && g_wg.pipe_clip_pop &&
         g_wg.pipe_clear_color && g_wg.pipe_blur && g_wg.pipe_present;
}

static WGPURenderPipeline get_draw_pipeline(uint32_t kind, uint8_t blend_mode, bool clip_test) {
  if (kind >= 5u) kind = 0u;
  if (blend_mode >= 15u) blend_mode = 0u;
  uint32_t ct = clip_test ? 1u : 0u;
  if (g_wg.draw_pipes[kind][blend_mode][ct]) {
    return g_wg.draw_pipes[kind][blend_mode][ct];
  }

  WGPUBlendState bs = wg_flash_blend(blend_mode);
  WGPUColorTargetState target = WGPU_COLOR_TARGET_STATE_INIT;
  target.format = WGPUTextureFormat_RGBA8Unorm;
  target.blend = &bs;
  target.writeMask = WGPUColorWriteMask_All;

  WGPUDepthStencilState ds = WGPU_DEPTH_STENCIL_STATE_INIT;
  ds.format = WGPUTextureFormat_Depth24PlusStencil8;
  ds.depthWriteEnabled = WGPUOptionalBool_False;
  ds.depthCompare = WGPUCompareFunction_Always;

  WGPUFragmentState frag = WGPU_FRAGMENT_STATE_INIT;
  frag.targetCount = 1u;
  frag.targets = &target;

  WGPURenderPipelineDescriptor pd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
  pd.primitive.topology = WGPUPrimitiveTopology_TriangleList;
  pd.primitive.cullMode = WGPUCullMode_None;
  pd.depthStencil = &ds;
  pd.multisample.count = WG_SAMPLE_COUNT;
  pd.fragment = &frag;

  WGPUVertexAttribute stroke_attr = WGPU_VERTEX_ATTRIBUTE_INIT;
  WGPUVertexBufferLayout stroke_vbl = WGPU_VERTEX_BUFFER_LAYOUT_INIT;

  if (kind == 0u) {
    /* solidCover */
    ds.stencilFront.compare = WGPUCompareFunction_Equal;
    ds.stencilFront.failOp = WGPUStencilOperation_Keep;
    ds.stencilFront.depthFailOp = WGPUStencilOperation_Keep;
    ds.stencilFront.passOp = WGPUStencilOperation_Zero;
    ds.stencilBack = ds.stencilFront;
    ds.stencilReadMask = 0xFFu;
    ds.stencilWriteMask = 0x01u;
    pd.layout = g_wg.pl_solid;
    pd.vertex.module = g_wg.mod_solid;
    pd.vertex.entryPoint = wg_sv("vs_cover_solid");
    frag.module = g_wg.mod_solid;
    frag.entryPoint = wg_sv("fs_solid");
  } else if (kind == 1u) {
    /* fullCover */
    ds.stencilFront.compare = WGPUCompareFunction_Equal;
    ds.stencilFront.failOp = WGPUStencilOperation_Keep;
    ds.stencilFront.depthFailOp = WGPUStencilOperation_Keep;
    ds.stencilFront.passOp = WGPUStencilOperation_Zero;
    ds.stencilBack = ds.stencilFront;
    ds.stencilReadMask = 0xFFu;
    ds.stencilWriteMask = 0x01u;
    pd.layout = g_wg.pl_tex1;
    pd.vertex.module = g_wg.mod_cover_full;
    pd.vertex.entryPoint = wg_sv("vs_cover_full");
    frag.module = g_wg.mod_cover_full;
    frag.entryPoint = wg_sv("fs_cover_full");
  } else if (kind == 2u) {
    /* stroke */
    ds.stencilFront.compare = WGPUCompareFunction_Equal;
    ds.stencilFront.failOp = WGPUStencilOperation_Keep;
    ds.stencilFront.depthFailOp = WGPUStencilOperation_Keep;
    ds.stencilFront.passOp = WGPUStencilOperation_Keep;
    ds.stencilBack = ds.stencilFront;
    ds.stencilReadMask = 0xFEu;
    ds.stencilWriteMask = 0x00u;
    stroke_attr.format = WGPUVertexFormat_Float32x2;
    stroke_attr.offset = 0u;
    stroke_attr.shaderLocation = 0u;
    stroke_vbl.stepMode = WGPUVertexStepMode_Vertex;
    stroke_vbl.arrayStride = 8u;
    stroke_vbl.attributeCount = 1u;
    stroke_vbl.attributes = &stroke_attr;
    pd.layout = g_wg.pl_solid;
    pd.vertex.module = g_wg.mod_solid;
    pd.vertex.entryPoint = wg_sv("vs_stroke");
    pd.vertex.bufferCount = 1u;
    pd.vertex.buffers = &stroke_vbl;
    frag.module = g_wg.mod_solid;
    frag.entryPoint = wg_sv("fs_solid");
  } else {
    /* composite (3) / compositeQuad (4) */
    ds.stencilFront.compare = clip_test ? WGPUCompareFunction_Equal : WGPUCompareFunction_Always;
    ds.stencilFront.failOp = WGPUStencilOperation_Keep;
    ds.stencilFront.depthFailOp = WGPUStencilOperation_Keep;
    ds.stencilFront.passOp = WGPUStencilOperation_Keep;
    ds.stencilBack = ds.stencilFront;
    ds.stencilReadMask = clip_test ? 0xFEu : 0x00u;
    ds.stencilWriteMask = 0x00u;
    pd.layout = g_wg.pl_tex1;
    pd.vertex.module = g_wg.mod_post1;
    pd.vertex.entryPoint = wg_sv(kind == 4u ? "vs_quad" : "vs_post");
    frag.module = g_wg.mod_post1;
    frag.entryPoint = wg_sv("fs_composite");
  }

  WGPURenderPipeline p = wgpuDeviceCreateRenderPipeline(g_wg.device, &pd);
  g_wg.draw_pipes[kind][blend_mode][ct] = p;
  return p;
}

/* ---- Render Targets & Filter Pool ------------------------------------------ */

static void destroy_filter_cache(void) {
  for (uint32_t i = 0u; i < WG_FILTER_CACHE_SLOTS; i++) {
    if (g_wg.fcache[i].used) {
      WG_SAFE_REL(wgpuBindGroupRelease, g_wg.fcache[i].bg);
      if (g_wg.fcache[i].tex) {
        wgpuTextureDestroy(g_wg.fcache[i].tex);
        wgpuTextureRelease(g_wg.fcache[i].tex);
        g_wg.fcache[i].tex = NULL;
      }
      g_wg.fcache[i].used = false;
    }
  }
  g_wg.fcache_bytes = 0u;
}

static void destroy_filter_pool(void) {
  for (uint32_t a = 0u; a < 3u; a++) {
    for (uint32_t b = 0u; b < 3u; b++) {
      WG_SAFE_REL(wgpuBindGroupRelease, g_wg.pair_bg[a][b]);
    }
  }
  for (uint32_t i = 0u; i < WG_MAX_FILTER_DEPTH; i++) {
    WG_SAFE_REL(wgpuTextureViewRelease, g_wg.filter_msaa[i].color_view);
    if (g_wg.filter_msaa[i].color_tex) {
      wgpuTextureDestroy(g_wg.filter_msaa[i].color_tex);
      wgpuTextureRelease(g_wg.filter_msaa[i].color_tex);
      g_wg.filter_msaa[i].color_tex = NULL;
    }
    WG_SAFE_REL(wgpuTextureViewRelease, g_wg.filter_msaa[i].ds_view);
    if (g_wg.filter_msaa[i].ds_tex) {
      wgpuTextureDestroy(g_wg.filter_msaa[i].ds_tex);
      wgpuTextureRelease(g_wg.filter_msaa[i].ds_tex);
      g_wg.filter_msaa[i].ds_tex = NULL;
    }
  }
  for (uint32_t i = 0u; i < 3u; i++) {
    WG_SAFE_REL(wgpuBindGroupRelease, g_wg.filter_pp[i].bg);
    WG_SAFE_REL(wgpuTextureViewRelease, g_wg.filter_pp[i].view);
    if (g_wg.filter_pp[i].tex) {
      wgpuTextureDestroy(g_wg.filter_pp[i].tex);
      wgpuTextureRelease(g_wg.filter_pp[i].tex);
      g_wg.filter_pp[i].tex = NULL;
    }
  }
  g_wg.fpool_w = 0u;
  g_wg.fpool_h = 0u;
  g_wg.fpool_ready = false;
}

static bool ensure_fbo(uint32_t w, uint32_t h) {
  if (w < 1u) w = 1u;
  if (h < 1u) h = 1u;
  if (g_wg.fbo_w == w && g_wg.fbo_h == h && g_wg.msaa_color_tex) return true;

  WG_SAFE_REL(wgpuBindGroupRelease, g_wg.msaa_resolve_bg);
  WG_SAFE_REL(wgpuTextureViewRelease, g_wg.msaa_color_view);
  if (g_wg.msaa_color_tex) { wgpuTextureDestroy(g_wg.msaa_color_tex); wgpuTextureRelease(g_wg.msaa_color_tex); g_wg.msaa_color_tex = NULL; }
  WG_SAFE_REL(wgpuTextureViewRelease, g_wg.msaa_resolve_view);
  if (g_wg.msaa_resolve_tex) { wgpuTextureDestroy(g_wg.msaa_resolve_tex); wgpuTextureRelease(g_wg.msaa_resolve_tex); g_wg.msaa_resolve_tex = NULL; }
  WG_SAFE_REL(wgpuTextureViewRelease, g_wg.msaa_ds_view);
  if (g_wg.msaa_ds_tex) { wgpuTextureDestroy(g_wg.msaa_ds_tex); wgpuTextureRelease(g_wg.msaa_ds_tex); g_wg.msaa_ds_tex = NULL; }
  destroy_filter_pool();

  WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
  td.dimension = WGPUTextureDimension_2D;
  td.size.width = w;
  td.size.height = h;
  td.size.depthOrArrayLayers = 1u;
  td.mipLevelCount = 1u;

  td.format = WGPUTextureFormat_RGBA8Unorm;
  td.sampleCount = WG_SAMPLE_COUNT;
  td.usage = WGPUTextureUsage_RenderAttachment;
  g_wg.msaa_color_tex = wgpuDeviceCreateTexture(g_wg.device, &td);
  g_wg.msaa_color_view = g_wg.msaa_color_tex ? wgpuTextureCreateView(g_wg.msaa_color_tex, NULL) : NULL;

  td.sampleCount = 1u;
  td.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopySrc;
  g_wg.msaa_resolve_tex = wgpuDeviceCreateTexture(g_wg.device, &td);
  g_wg.msaa_resolve_view = g_wg.msaa_resolve_tex ? wgpuTextureCreateView(g_wg.msaa_resolve_tex, NULL) : NULL;

  td.format = WGPUTextureFormat_Depth24PlusStencil8;
  td.sampleCount = WG_SAMPLE_COUNT;
  td.usage = WGPUTextureUsage_RenderAttachment;
  g_wg.msaa_ds_tex = wgpuDeviceCreateTexture(g_wg.device, &td);
  g_wg.msaa_ds_view = g_wg.msaa_ds_tex ? wgpuTextureCreateView(g_wg.msaa_ds_tex, NULL) : NULL;

  if (!g_wg.msaa_color_view || !g_wg.msaa_resolve_view || !g_wg.msaa_ds_view) return false;

  WGPUBindGroupEntry ents[2] = { WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT };
  ents[0].binding = 0u; ents[0].textureView = g_wg.msaa_resolve_view;
  ents[1].binding = 1u; ents[1].sampler = g_wg.samp_near_clamp;
  WGPUBindGroupDescriptor bgd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
  bgd.layout = g_wg.bgl_tex1;
  bgd.entryCount = 2u;
  bgd.entries = ents;
  g_wg.msaa_resolve_bg = wgpuDeviceCreateBindGroup(g_wg.device, &bgd);

  g_wg.fbo_w = w;
  g_wg.fbo_h = h;
  return g_wg.msaa_resolve_bg != NULL;
}

static bool ensure_filter_pool(uint32_t w, uint32_t h, int slot) {
  if (slot < 0 || slot >= (int)WG_MAX_FILTER_DEPTH) return false;
  if (g_wg.fpool_ready && (g_wg.fpool_w != w || g_wg.fpool_h != h)) {
    destroy_filter_pool();
  }

  WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
  td.dimension = WGPUTextureDimension_2D;
  td.size.width = w;
  td.size.height = h;
  td.size.depthOrArrayLayers = 1u;
  td.mipLevelCount = 1u;

  if (!g_wg.fpool_ready) {
    for (uint32_t i = 0u; i < 3u; i++) {
      td.format = WGPUTextureFormat_RGBA8Unorm;
      td.sampleCount = 1u;
      td.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopySrc;
      g_wg.filter_pp[i].tex = wgpuDeviceCreateTexture(g_wg.device, &td);
      g_wg.filter_pp[i].view = wgpuTextureCreateView(g_wg.filter_pp[i].tex, NULL);

      WGPUBindGroupEntry ents[2] = { WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT };
      ents[0].binding = 0u; ents[0].textureView = g_wg.filter_pp[i].view;
      ents[1].binding = 1u; ents[1].sampler = g_wg.samp_lin_clamp;
      WGPUBindGroupDescriptor bgd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
      bgd.layout = g_wg.bgl_tex1;
      bgd.entryCount = 2u;
      bgd.entries = ents;
      g_wg.filter_pp[i].bg = wgpuDeviceCreateBindGroup(g_wg.device, &bgd);
    }

    for (uint32_t a = 0u; a < 3u; a++) {
      for (uint32_t b = 0u; b < 3u; b++) {
        WGPUBindGroupEntry ents[3] = {
          WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT
        };
        ents[0].binding = 0u; ents[0].textureView = g_wg.filter_pp[a].view;
        ents[1].binding = 1u; ents[1].textureView = g_wg.filter_pp[b].view;
        ents[2].binding = 2u; ents[2].sampler = g_wg.samp_lin_clamp;
        WGPUBindGroupDescriptor bgd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
        bgd.layout = g_wg.bgl_tex2;
        bgd.entryCount = 3u;
        bgd.entries = ents;
        g_wg.pair_bg[a][b] = wgpuDeviceCreateBindGroup(g_wg.device, &bgd);
      }
    }

    g_wg.fpool_w = w;
    g_wg.fpool_h = h;
    g_wg.fpool_ready = true;
  }

  /* Allocate each nested 4x MSAA filter slot lazily on first use */
  if (!g_wg.filter_msaa[slot].color_tex) {
    td.format = WGPUTextureFormat_RGBA8Unorm;
    td.sampleCount = WG_SAMPLE_COUNT;
    td.usage = WGPUTextureUsage_RenderAttachment;
    g_wg.filter_msaa[slot].color_tex = wgpuDeviceCreateTexture(g_wg.device, &td);
    g_wg.filter_msaa[slot].color_view = g_wg.filter_msaa[slot].color_tex
      ? wgpuTextureCreateView(g_wg.filter_msaa[slot].color_tex, NULL) : NULL;

    td.format = WGPUTextureFormat_Depth24PlusStencil8;
    td.sampleCount = WG_SAMPLE_COUNT;
    td.usage = WGPUTextureUsage_RenderAttachment;
    g_wg.filter_msaa[slot].ds_tex = wgpuDeviceCreateTexture(g_wg.device, &td);
    g_wg.filter_msaa[slot].ds_view = g_wg.filter_msaa[slot].ds_tex
      ? wgpuTextureCreateView(g_wg.filter_msaa[slot].ds_tex, NULL) : NULL;
  }
  return g_wg.filter_msaa[slot].color_view != NULL && g_wg.filter_msaa[slot].ds_view != NULL;
}

static void configure_surface(uint32_t w, uint32_t h) {
  if (!g_wg.surface || !g_wg.device) return;
  if (w < 1u) w = 1u;
  if (h < 1u) h = 1u;
  WGPUSurfaceConfiguration sc = WGPU_SURFACE_CONFIGURATION_INIT;
  sc.device = g_wg.device;
  sc.format = g_wg.surface_format;
  sc.usage = WGPUTextureUsage_RenderAttachment;
  sc.width = w;
  sc.height = h;
  sc.presentMode = g_wg.surface_present;
  sc.alphaMode = g_wg.surface_alpha;
  wgpuSurfaceConfigure(g_wg.surface, &sc);
  g_wg.surface_configured = true;
}

/* ---- 2D Shape & Texture Upload / Eviction ---------------------------------- */

static void free_shape(uint16_t id) {
  WgShape *sh = &g_wg.shapes[id];
  if (!sh->used) return;
  if (sh->vb) defer_release_buf(sh->vb);
  for (uint16_t li = 0u; li < sh->layer_cnt; li++) {
    WgLayer *ly = &sh->layers[li];
    free(ly->fills);
    free(ly->strokes);
  }
  free(sh->layers);
  free(sh->bmp_ids);
  memset(sh, 0, sizeof(*sh));
}

static void free_tex(uint16_t id) {
  WgTex *tx = &g_wg.textures[id];
  if (!tx->used) return;
  WG_SAFE_REL(wgpuBindGroupRelease, tx->bg_repeat);
  WG_SAFE_REL(wgpuBindGroupRelease, tx->bg_clamp);
  defer_release_tex(tx->tex, tx->view);
  memset(tx, 0, sizeof(*tx));
}

static void upload_tex_rgba(uint16_t id, uint32_t w, uint32_t h, const uint8_t *rgba) {
  free_tex(id);
  if (w == 0u || h == 0u || !rgba) return;

  WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
  td.dimension = WGPUTextureDimension_2D;
  td.size.width = w;
  td.size.height = h;
  td.size.depthOrArrayLayers = 1u;
  td.mipLevelCount = 1u;
  td.sampleCount = 1u;
  td.format = WGPUTextureFormat_RGBA8Unorm;
  td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;

  WGPUTexture tex = wgpuDeviceCreateTexture(g_wg.device, &td);
  if (!tex) return;

  WGPUTexelCopyTextureInfo dst = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
  dst.texture = tex;
  dst.aspect = WGPUTextureAspect_All;

  WGPUTexelCopyBufferLayout layout = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
  layout.bytesPerRow = w * 4u;
  layout.rowsPerImage = h;

  WGPUExtent3D ext = { w, h, 1u };
  wgpuQueueWriteTexture(g_wg.queue, &dst, rgba, (size_t)w * (size_t)h * 4u, &layout, &ext);

  WGPUTextureView view = wgpuTextureCreateView(tex, NULL);
  WGPUBindGroupEntry ents[2] = { WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT };
  ents[0].binding = 0u; ents[0].textureView = view;
  WGPUBindGroupDescriptor bgd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
  bgd.layout = g_wg.bgl_tex1;
  bgd.entryCount = 2u;
  bgd.entries = ents;

  ents[1].binding = 1u; ents[1].sampler = g_wg.samp_lin_repeat;
  WGPUBindGroup bg_rep = wgpuDeviceCreateBindGroup(g_wg.device, &bgd);
  ents[1].binding = 1u; ents[1].sampler = g_wg.samp_lin_clamp;
  WGPUBindGroup bg_clm = wgpuDeviceCreateBindGroup(g_wg.device, &bgd);

  WgTex *tx = &g_wg.textures[id];
  tx->used = true;
  tx->ver = ++g_wg.resource_ver;
  tx->w = w;
  tx->h = h;
  tx->tex = tex;
  tx->view = view;
  tx->bg_repeat = bg_rep;
  tx->bg_clamp = bg_clm;
}

static void upload_tex_jpeg(uint16_t id, const uint8_t *jpg, uint32_t jlen,
                            const uint8_t *alpha, uint32_t alen) {
  if (!jpg || jlen == 0u) return;
#if defined(_WIN32)
  if (!g_wg.wic) return;
  IWICStream *stream = NULL;
  IWICBitmapDecoder *dec = NULL;
  IWICBitmapFrameDecode *frame = NULL;
  IWICFormatConverter *conv = NULL;
  if (FAILED(IWICImagingFactory_CreateStream(g_wg.wic, &stream))) goto cleanup;
  if (FAILED(IWICStream_InitializeFromMemory(stream, (BYTE *)jpg, jlen))) goto cleanup;
  if (FAILED(IWICImagingFactory_CreateDecoderFromStream(g_wg.wic, (IStream *)stream, NULL,
                                                        WICDecodeMetadataCacheOnDemand, &dec))) goto cleanup;
  if (FAILED(IWICBitmapDecoder_GetFrame(dec, 0, &frame))) goto cleanup;
  if (FAILED(IWICImagingFactory_CreateFormatConverter(g_wg.wic, &conv))) goto cleanup;
  if (FAILED(IWICFormatConverter_Initialize(conv, (IWICBitmapSource *)frame,
                                            &kWgGUID_WICPixelFormat32bppRGBA,
                                            WICBitmapDitherTypeNone, NULL, 0.0,
                                            WICBitmapPaletteTypeCustom))) goto cleanup;
  UINT w = 0u, h = 0u;
  IWICFormatConverter_GetSize(conv, &w, &h);
  if (w > 0u && h > 0u && w <= 8192u && h <= 8192u && (uint64_t)w * (uint64_t)h <= 16777216ull) {
    size_t cnt = (size_t)w * (size_t)h;
    uint8_t *rgba = (uint8_t *)malloc(cnt * 4u);
    if (rgba) {
      if (SUCCEEDED(IWICFormatConverter_CopyPixels(conv, NULL, w * 4u, (UINT)(cnt * 4u), rgba))) {
        if (alpha && alen > 0u) {
          for (size_t i = 0u; i < cnt; i++) {
            uint8_t a = (i < (size_t)alen) ? alpha[i] : 0u;
            size_t p = i * 4u;
            rgba[p + 0u] = wg_unpremul_u8(rgba[p + 0u], a);
            rgba[p + 1u] = wg_unpremul_u8(rgba[p + 1u], a);
            rgba[p + 2u] = wg_unpremul_u8(rgba[p + 2u], a);
            rgba[p + 3u] = a;
          }
        }
        upload_tex_rgba(id, w, h, rgba);
      }
      free(rgba);
    }
  }
cleanup:
  if (conv) IWICFormatConverter_Release(conv);
  if (frame) IWICBitmapFrameDecode_Release(frame);
  if (dec) IWICBitmapDecoder_Release(dec);
  if (stream) IWICStream_Release(stream);
#elif defined(__APPLE__)
  CFDataRef data = CFDataCreate(kCFAllocatorDefault, jpg, (CFIndex)jlen);
  if (!data) return;
  CGImageSourceRef src = CGImageSourceCreateWithData(data, NULL);
  CFRelease(data);
  if (!src) return;
  CGImageRef img = CGImageSourceCreateImageAtIndex(src, 0, NULL);
  CFRelease(src);
  if (!img) return;
  size_t w = CGImageGetWidth(img), h = CGImageGetHeight(img);
  if (w > 0u && h > 0u && w <= 8192u && h <= 8192u) {
    uint8_t *rgba = (uint8_t *)calloc(w * h, 4u);
    if (rgba) {
      CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
      CGContextRef ctx = CGBitmapContextCreate(
        rgba, w, h, 8, w * 4u, cs,
        (uint32_t)kCGImageAlphaPremultipliedLast | (uint32_t)kCGBitmapByteOrder32Big);
      if (ctx) {
        CGContextDrawImage(ctx, CGRectMake(0, 0, (CGFloat)w, (CGFloat)h), img);
        CGContextRelease(ctx);
        size_t cnt = w * h;
        for (size_t i = 0u; i < cnt; i++) {
          size_t p = i * 4u;
          uint8_t a = (alpha && alen > 0u) ? ((i < (size_t)alen) ? alpha[i] : 0u) : rgba[p + 3u];
          rgba[p + 0u] = wg_unpremul_u8(rgba[p + 0u], a);
          rgba[p + 1u] = wg_unpremul_u8(rgba[p + 1u], a);
          rgba[p + 2u] = wg_unpremul_u8(rgba[p + 2u], a);
          rgba[p + 3u] = a;
        }
        upload_tex_rgba(id, (uint32_t)w, (uint32_t)h, rgba);
      }
      CGColorSpaceRelease(cs);
      free(rgba);
    }
  }
  CGImageRelease(img);
#elif defined(__linux__) && defined(CF_HAVE_LIBJPEG)
  struct jpeg_decompress_struct cinfo;
  struct jpeg_error_mgr jerr;
  cinfo.err = jpeg_std_error(&jerr);
  jpeg_create_decompress(&cinfo);
  jpeg_mem_src(&cinfo, jpg, jlen);
  if (jpeg_read_header(&cinfo, TRUE) == JPEG_HEADER_OK) {
    cinfo.out_color_space = JCS_RGB;
    jpeg_start_decompress(&cinfo);
    uint32_t w = cinfo.output_width, h = cinfo.output_height;
    uint8_t *row = (uint8_t *)malloc((size_t)w * 3u);
    uint8_t *rgba = (uint8_t *)calloc((size_t)w * (size_t)h, 4u);
    if (row && rgba && w > 0u && h > 0u) {
      while (cinfo.output_scanline < h) {
        uint32_t y = cinfo.output_scanline;
        JSAMPROW rp[1] = { row };
        jpeg_read_scanlines(&cinfo, rp, 1);
        for (uint32_t x = 0u; x < w; x++) {
          size_t idx = (size_t)y * w + x;
          size_t di = idx * 4u;
          uint8_t a = (alpha && alen > 0u) ? ((idx < (size_t)alen) ? alpha[idx] : 0u) : 255u;
          rgba[di + 0u] = wg_unpremul_u8(row[x * 3u + 0u], a);
          rgba[di + 1u] = wg_unpremul_u8(row[x * 3u + 1u], a);
          rgba[di + 2u] = wg_unpremul_u8(row[x * 3u + 2u], a);
          rgba[di + 3u] = a;
        }
      }
      upload_tex_rgba(id, w, h, rgba);
    }
    free(row);
    free(rgba);
    jpeg_finish_decompress(&cinfo);
  }
  jpeg_destroy_decompress(&cinfo);
#else
  (void)alpha; (void)alen;
  uint8_t fallback[4] = { 0, 0, 0, 0 };
  upload_tex_rgba(id, 1u, 1u, fallback);
#endif
}

static WGPUBuffer create_vertex_buf(const void *data, size_t byte_len) {
  if (!data || byte_len == 0u) return NULL;
  size_t aligned = (byte_len + 3u) & ~(size_t)3u;
  WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
  bd.size = aligned;
  bd.usage = WGPUBufferUsage_Vertex | WGPUBufferUsage_CopyDst;
  WGPUBuffer buf = wgpuDeviceCreateBuffer(g_wg.device, &bd);
  if (buf) wgpuQueueWriteBuffer(g_wg.queue, buf, 0u, data, aligned);
  return buf;
}

static void upload_shape(WgRd *r) {
  uint16_t cid = wg_u16(r);
  (void)wg_u8(r); /* flags */
  uint16_t layer_cnt = wg_u16(r);
  free_shape(cid);

  WgShape *sh = &g_wg.shapes[cid];
  sh->used = true;
  sh->ver = ++g_wg.resource_ver;
  sh->min_x = 1e30f; sh->min_y = 1e30f;
  sh->max_x = -1e30f; sh->max_y = -1e30f;
  sh->layer_cnt = layer_cnt;
  sh->layers = layer_cnt ? (WgLayer *)calloc(layer_cnt, sizeof(WgLayer)) : NULL;

  uint16_t bmp_tmp[64];
  uint16_t bmp_n = 0u;

  /* Pack all fill & stroke batches of this shape into one shared WGPUBuffer */
  uint8_t *vpack = NULL;
  size_t vpack_len = 0u, vpack_cap = 0u;

  for (uint16_t li = 0u; li < layer_cnt; li++) {
    WgLayer *ly = &sh->layers[li];
    uint16_t fill_cnt = wg_u16(r);
    ly->fill_cnt = fill_cnt;
    ly->fills = fill_cnt ? (WgFillBatch *)calloc(fill_cnt, sizeof(WgFillBatch)) : NULL;

    for (uint16_t fi = 0u; fi < fill_cnt; fi++) {
      WgFillBatch *fb = &ly->fills[fi];
      fb->fill_kind = wg_u8(r);
      fb->spread_mode = wg_u8(r);
      fb->bmp_clip = wg_u8(r);
      uint8_t scnt = wg_u8(r);
      fb->stop_cnt = (scnt > 16u) ? 16u : scnt;
      fb->bmp_id = wg_u16(r);
      fb->solid[0] = (float)wg_u8(r) / 255.0f;
      fb->solid[1] = (float)wg_u8(r) / 255.0f;
      fb->solid[2] = (float)wg_u8(r) / 255.0f;
      fb->solid[3] = (float)wg_u8(r) / 255.0f;
      fb->focal = wg_f32(r);
      for (int k = 0; k < 6; k++) fb->inv_mat[k] = wg_f32(r);
      if (fb->fill_kind == 4u && fb->bmp_id != 0u && bmp_n < 64u) {
        bool dup = false;
        for (uint16_t bi = 0u; bi < bmp_n; bi++) if (bmp_tmp[bi] == fb->bmp_id) { dup = true; break; }
        if (!dup) bmp_tmp[bmp_n++] = fb->bmp_id;
      }
      fb->bbox[0] = wg_f32(r); fb->bbox[1] = wg_f32(r);
      fb->bbox[2] = wg_f32(r); fb->bbox[3] = wg_f32(r);
      if (fb->bbox[0] < sh->min_x) sh->min_x = fb->bbox[0];
      if (fb->bbox[1] < sh->min_y) sh->min_y = fb->bbox[1];
      if (fb->bbox[2] > sh->max_x) sh->max_x = fb->bbox[2];
      if (fb->bbox[3] > sh->max_y) sh->max_y = fb->bbox[3];

      for (uint8_t si = 0u; si < scnt; si++) {
        uint8_t rat = wg_u8(r), sr = wg_u8(r), sg = wg_u8(r), sb = wg_u8(r), sa = wg_u8(r);
        if (si < 16u) {
          fb->grad_ratios[si] = (float)rat / 255.0f;
          fb->grad_colors[si * 4u + 0u] = (float)sr / 255.0f;
          fb->grad_colors[si * 4u + 1u] = (float)sg / 255.0f;
          fb->grad_colors[si * 4u + 2u] = (float)sb / 255.0f;
          fb->grad_colors[si * 4u + 3u] = (float)sa / 255.0f;
        }
      }
      uint32_t tcnt = wg_u32(r);
      size_t vbytes = (size_t)tcnt * 48u;
      if (tcnt > 0u && wg_has(r, vbytes)) {
        size_t off = (vpack_len + 15u) & ~(size_t)15u;
        size_t need = off + vbytes;
        if (need > vpack_cap) {
          size_t nc = vpack_cap ? (vpack_cap * 2u) : 4096u;
          while (nc < need) nc *= 2u;
          uint8_t *np = (uint8_t *)realloc(vpack, nc);
          if (np) { vpack = np; vpack_cap = nc; }
        }
        if (vpack && need <= vpack_cap) {
          if (off > vpack_len) memset(vpack + vpack_len, 0, off - vpack_len);
          memcpy(vpack + off, r->p + r->pos, vbytes);
          fb->tri_cnt = tcnt;
          fb->vb_off = (uint32_t)off;
          fb->vb_size = (uint32_t)vbytes;
          vpack_len = need;
        }
        r->pos += vbytes;
      } else {
        r->pos = (r->pos + vbytes <= r->len) ? (r->pos + vbytes) : r->len;
      }
    }

    uint16_t stroke_cnt = wg_u16(r);
    ly->stroke_cnt = stroke_cnt;
    ly->strokes = stroke_cnt ? (WgStrokeBatch *)calloc(stroke_cnt, sizeof(WgStrokeBatch)) : NULL;

    for (uint16_t si = 0u; si < stroke_cnt; si++) {
      WgStrokeBatch *sb = &ly->strokes[si];
      sb->col[0] = (float)wg_u8(r) / 255.0f;
      sb->col[1] = (float)wg_u8(r) / 255.0f;
      sb->col[2] = (float)wg_u8(r) / 255.0f;
      sb->col[3] = (float)wg_u8(r) / 255.0f;
      uint32_t tcnt = wg_u32(r);
      size_t vbytes = (size_t)tcnt * 24u;
      if (tcnt > 0u && wg_has(r, vbytes)) {
        const uint8_t *vp = r->p + r->pos;
        for (uint32_t vi = 0u; vi < tcnt * 3u; vi++) {
          float px = 0.0f, py = 0.0f;
          memcpy(&px, vp + vi * 8u, 4u);
          memcpy(&py, vp + vi * 8u + 4u, 4u);
          if (px < sh->min_x) sh->min_x = px;
          if (px > sh->max_x) sh->max_x = px;
          if (py < sh->min_y) sh->min_y = py;
          if (py > sh->max_y) sh->max_y = py;
        }
        size_t off = (vpack_len + 15u) & ~(size_t)15u;
        size_t need = off + vbytes;
        if (need > vpack_cap) {
          size_t nc = vpack_cap ? (vpack_cap * 2u) : 4096u;
          while (nc < need) nc *= 2u;
          uint8_t *np = (uint8_t *)realloc(vpack, nc);
          if (np) { vpack = np; vpack_cap = nc; }
        }
        if (vpack && need <= vpack_cap) {
          if (off > vpack_len) memset(vpack + vpack_len, 0, off - vpack_len);
          memcpy(vpack + off, vp, vbytes);
          sb->tri_cnt = tcnt;
          sb->vb_off = (uint32_t)off;
          sb->vb_size = (uint32_t)vbytes;
          vpack_len = need;
        }
        r->pos += vbytes;
      } else {
        r->pos = (r->pos + vbytes <= r->len) ? (r->pos + vbytes) : r->len;
      }
    }
  }

  if (vpack && vpack_len > 0u) {
    sh->vb = create_vertex_buf(vpack, vpack_len);
  }
  free(vpack);

  if (bmp_n > 0u) {
    sh->bmp_ids = (uint16_t *)malloc(bmp_n * sizeof(uint16_t));
    if (sh->bmp_ids) {
      memcpy(sh->bmp_ids, bmp_tmp, bmp_n * sizeof(uint16_t));
      sh->bmp_cnt = bmp_n;
    }
  }
}

/* ---- Stage3D Resource Management ------------------------------------------- */

static void clear_stage3d_resources(void) {
  for (uint32_t i = 0u; i < g_wg.s3d_vb_cap; i++) {
    if (g_wg.s3d_vbs[i].buf) { wgpuBufferDestroy(g_wg.s3d_vbs[i].buf); wgpuBufferRelease(g_wg.s3d_vbs[i].buf); }
  }
  free(g_wg.s3d_vbs); g_wg.s3d_vbs = NULL; g_wg.s3d_vb_cap = 0u;

  for (uint32_t i = 0u; i < g_wg.s3d_ib_cap; i++) {
    if (g_wg.s3d_ibs[i].buf) { wgpuBufferDestroy(g_wg.s3d_ibs[i].buf); wgpuBufferRelease(g_wg.s3d_ibs[i].buf); }
  }
  free(g_wg.s3d_ibs); g_wg.s3d_ibs = NULL; g_wg.s3d_ib_cap = 0u;

  for (uint32_t i = 0u; i < g_wg.s3d_tex_cap; i++) {
    WG_SAFE_REL(wgpuTextureViewRelease, g_wg.s3d_texs[i].view);
    if (g_wg.s3d_texs[i].tex) { wgpuTextureDestroy(g_wg.s3d_texs[i].tex); wgpuTextureRelease(g_wg.s3d_texs[i].tex); }
  }
  free(g_wg.s3d_texs); g_wg.s3d_texs = NULL; g_wg.s3d_tex_cap = 0u;

  for (uint32_t i = 0u; i < g_wg.s3d_prog_cap; i++) {
    WG_SAFE_REL(wgpuBindGroupRelease, g_wg.s3d_progs[i].last_tex_bg);
    if (g_wg.s3d_progs[i].bgl_tex) {
      WG_SAFE_REL(wgpuPipelineLayoutRelease, g_wg.s3d_progs[i].pipe_layout);
      WG_SAFE_REL(wgpuBindGroupLayoutRelease, g_wg.s3d_progs[i].bgl_tex);
    }
    WG_SAFE_REL(wgpuShaderModuleRelease, g_wg.s3d_progs[i].vs_mod);
    WG_SAFE_REL(wgpuShaderModuleRelease, g_wg.s3d_progs[i].fs_mod);
  }
  free(g_wg.s3d_progs); g_wg.s3d_progs = NULL; g_wg.s3d_prog_cap = 0u;

  for (uint32_t i = 0u; i < WG_S3D_MAX_PIPES; i++) {
    WG_SAFE_REL(wgpuRenderPipelineRelease, g_wg.s3d_pipes[i].pipe);
    g_wg.s3d_pipes[i].used = false;
  }
}

static WGPUSampler get_s3d_sampler(uint8_t wrap, uint8_t filter, uint8_t mipmap) {
  uint32_t key = (uint32_t)(wrap & 3u) | ((uint32_t)(filter & 7u) << 2) | ((uint32_t)(mipmap & 3u) << 5);
  for (uint32_t i = 0u; i < WG_S3D_MAX_SAMPLERS; i++) {
    if (g_wg.s3d_samplers[i].used && g_wg.s3d_samplers[i].key == key) return g_wg.s3d_samplers[i].sampler;
  }
  WGPUSamplerDescriptor sd = WGPU_SAMPLER_DESCRIPTOR_INIT;
  sd.addressModeU = (wrap == 1u || wrap == 3u) ? WGPUAddressMode_Repeat : WGPUAddressMode_ClampToEdge;
  sd.addressModeV = (wrap == 1u || wrap == 2u) ? WGPUAddressMode_Repeat : WGPUAddressMode_ClampToEdge;
  sd.addressModeW = sd.addressModeU;
  sd.magFilter = (filter == 0u) ? WGPUFilterMode_Nearest : WGPUFilterMode_Linear;
  sd.minFilter = sd.magFilter;
  sd.mipmapFilter = (mipmap == 2u) ? WGPUMipmapFilterMode_Linear : WGPUMipmapFilterMode_Nearest;
  WGPUSampler s = wgpuDeviceCreateSampler(g_wg.device, &sd);
  for (uint32_t i = 0u; i < WG_S3D_MAX_SAMPLERS; i++) {
    if (!g_wg.s3d_samplers[i].used) {
      g_wg.s3d_samplers[i].used = true;
      g_wg.s3d_samplers[i].key = key;
      g_wg.s3d_samplers[i].sampler = s;
      return s;
    }
  }
  return g_wg.samp_lin_clamp;
}

static WGPUTextureView get_s3d_dummy_view(uint8_t dim) {
  if (dim == 1u) {
    if (!g_wg.s3d_dummy_cube_tex) {
      WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
      td.dimension = WGPUTextureDimension_2D;
      td.size.width = 1u; td.size.height = 1u; td.size.depthOrArrayLayers = 6u;
      td.format = WGPUTextureFormat_RGBA8Unorm;
      td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
      g_wg.s3d_dummy_cube_tex = wgpuDeviceCreateTexture(g_wg.device, &td);
      WGPUTextureViewDescriptor vd = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
      vd.dimension = WGPUTextureViewDimension_Cube;
      g_wg.s3d_dummy_cube_view = wgpuTextureCreateView(g_wg.s3d_dummy_cube_tex, &vd);
    }
    return g_wg.s3d_dummy_cube_view;
  }
  if (dim == 2u) {
    if (!g_wg.s3d_dummy_3d_tex) {
      WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
      td.dimension = WGPUTextureDimension_3D;
      td.size.width = 1u; td.size.height = 1u; td.size.depthOrArrayLayers = 1u;
      td.format = WGPUTextureFormat_RGBA8Unorm;
      td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
      g_wg.s3d_dummy_3d_tex = wgpuDeviceCreateTexture(g_wg.device, &td);
      WGPUTextureViewDescriptor vd = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
      vd.dimension = WGPUTextureViewDimension_3D;
      g_wg.s3d_dummy_3d_view = wgpuTextureCreateView(g_wg.s3d_dummy_3d_tex, &vd);
    }
    return g_wg.s3d_dummy_3d_view;
  }
  return g_wg.dummy_view;
}

/* ---- Frame Execution Context ----------------------------------------------- */

typedef struct {
  int     slot;
  int     prev_target_kind; /* -1 = main, 0..3 = filter slot */
  uint8_t saved_parent_blend;
  uint8_t composite_blend;
  uint8_t inner_blend;
  uint8_t parent_clip_lvl;
  uint8_t init_stencil_val;
  bool    stencil_init;
  bool    pass_inited;
  bool    drawn_yet;
  bool    captured_leading;
  bool    blend_changed_after_draw;
  float   min_x, min_y, max_x, max_y;
  bool    has_cache_key;
  uint64_t cache_hash;
  uint32_t cache_stream_len;
} WgFilterFrame;

typedef struct {
  uint8_t  kind;
  uint8_t  r, g, b, a;
  float    blur_x, blur_y, strength, distance, angle_rad;
  uint8_t  passes, flags;
  float    matrix[20];
  uint8_t  conv_x, conv_y;
  float    conv_div, conv_bias;
  float    conv_k[25];
  uint16_t disp_tex_id;
  uint8_t  disp_cx, disp_cy, disp_mode;
  float    disp_sx, disp_sy, disp_mx, disp_my;
  uint8_t  grad_cnt;
  float    grad_colors[32];
  float    grad_ratios[8];
} WgFilterSpec;

typedef struct {
  WGPUCommandEncoder    enc;
  WGPURenderPassEncoder pass;
  uint32_t              cw, ch;
  int32_t               vp_x, vp_y, vp_w, vp_h;
  float                 min_x, min_y, stage_w, stage_h, inv_w, inv_h, sc;
  bool                  main_inited;
  WGPUColor             main_clear_color;
  int                   cur_target_kind; /* -1 = main, 0..3 = filter slot */
  bool                  cur_pass_vp_full;
  WgFilterFrame         fstack[WG_MAX_FILTER_DEPTH];
  int                   fdepth;
  uint8_t               active_blend;
} WgExecCtx;

static void end_active_pass(WgExecCtx *ec) {
  if (ec->pass) {
    wgpuRenderPassEncoderEnd(ec->pass);
    wgpuRenderPassEncoderRelease(ec->pass);
    ec->pass = NULL;
  }
}

static void flush_mid_frame(WgExecCtx *ec) {
  end_active_pass(ec);
  if (g_wg.uni_offset > 0u) {
    wgpuQueueWriteBuffer(g_wg.queue, g_wg.uni_buf, 0u, g_wg.uni_staging, g_wg.uni_offset);
    g_wg.uni_offset = 0u;
  }
  WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(ec->enc, NULL);
  wgpuCommandEncoderRelease(ec->enc);
  wgpuQueueSubmit(g_wg.queue, 1u, &cmd);
  wgpuCommandBufferRelease(cmd);
  wgpuDevicePoll(g_wg.device, WGPU_FALSE, NULL);
  ec->enc = wgpuDeviceCreateCommandEncoder(g_wg.device, NULL);
}

static uint32_t alloc_uni(WgExecCtx *ec, uint32_t byte_size) {
  if (g_wg.uni_offset + byte_size > WG_UNI_CAP) {
    flush_mid_frame(ec);
    g_wg.uni_offset = 0u;
  }
  uint32_t off = g_wg.uni_offset;
  g_wg.uni_offset += byte_size;
  return off;
}

static WGPURenderPassEncoder ensure_active_pass(WgExecCtx *ec, bool full_vp) {
  if (ec->pass) {
    if (ec->cur_pass_vp_full != full_vp) {
      if (full_vp) wgpuRenderPassEncoderSetViewport(ec->pass, 0.0f, 0.0f, (float)ec->cw, (float)ec->ch, 0.0f, 1.0f);
      else wgpuRenderPassEncoderSetViewport(ec->pass, (float)ec->vp_x, (float)ec->vp_y, (float)ec->vp_w, (float)ec->vp_h, 0.0f, 1.0f);
      ec->cur_pass_vp_full = full_vp;
    }
    return ec->pass;
  }

  WGPURenderPassColorAttachment ca = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
  WGPURenderPassDepthStencilAttachment dsa = WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
  if (ec->cur_target_kind < 0) {
    bool first = !ec->main_inited;
    ec->main_inited = true;
    ca.view = g_wg.msaa_color_view;
    ca.clearValue = ec->main_clear_color;
    ca.loadOp = first ? WGPULoadOp_Clear : WGPULoadOp_Load;
    ca.storeOp = WGPUStoreOp_Store;
    dsa.view = g_wg.msaa_ds_view;
    dsa.depthClearValue = 1.0f;
    dsa.depthLoadOp = first ? WGPULoadOp_Clear : WGPULoadOp_Load;
    dsa.depthStoreOp = WGPUStoreOp_Store;
    dsa.stencilClearValue = 0u;
    dsa.stencilLoadOp = first ? WGPULoadOp_Clear : WGPULoadOp_Load;
    dsa.stencilStoreOp = WGPUStoreOp_Store;
  } else {
    WgFilterFrame *fr = &ec->fstack[ec->fdepth - 1];
    WgFilterMsaaSlot *sl = &g_wg.filter_msaa[fr->slot];
    bool first = !fr->pass_inited;
    fr->pass_inited = true;
    ca.view = sl->color_view;
    ca.clearValue.r = 0.0; ca.clearValue.g = 0.0; ca.clearValue.b = 0.0; ca.clearValue.a = 0.0;
    ca.loadOp = first ? WGPULoadOp_Clear : WGPULoadOp_Load;
    ca.storeOp = WGPUStoreOp_Store;
    dsa.view = sl->ds_view;
    dsa.depthClearValue = 1.0f;
    dsa.depthLoadOp = first ? WGPULoadOp_Clear : WGPULoadOp_Load;
    dsa.depthStoreOp = WGPUStoreOp_Store;
    dsa.stencilClearValue = fr->init_stencil_val;
    dsa.stencilLoadOp = first ? WGPULoadOp_Clear : WGPULoadOp_Load;
    dsa.stencilStoreOp = WGPUStoreOp_Store;
  }

  WGPURenderPassDescriptor rpd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
  rpd.colorAttachmentCount = 1u;
  rpd.colorAttachments = &ca;
  rpd.depthStencilAttachment = &dsa;
  ec->pass = wgpuCommandEncoderBeginRenderPass(ec->enc, &rpd);
  if (full_vp) wgpuRenderPassEncoderSetViewport(ec->pass, 0.0f, 0.0f, (float)ec->cw, (float)ec->ch, 0.0f, 1.0f);
  else wgpuRenderPassEncoderSetViewport(ec->pass, (float)ec->vp_x, (float)ec->vp_y, (float)ec->vp_w, (float)ec->vp_h, 0.0f, 1.0f);
  wgpuRenderPassEncoderSetScissorRect(ec->pass, 0u, 0u, ec->cw, ec->ch);
  ec->cur_pass_vp_full = full_vp;
  return ec->pass;
}

/* ---- Uniform Writers ------------------------------------------------------- */

static void write_solid_uni(uint32_t off,
                            float ma, float mb, float mc, float md, float mtx, float mty,
                            float min_x, float min_y, float inv_w, float inv_h,
                            float b0, float b1, float b2, float b3,
                            const float cxm[4], const float cxa[4],
                            const float solid[4], const float *cm_mat, uint8_t blend_mode) {
  float *f = (float *)(g_wg.uni_staging + off);
  f[0]  = ma;     f[1]  = mc;     f[2]  = mtx;    f[3]  = 0.0f;
  f[4]  = mb;     f[5]  = md;     f[6]  = mty;    f[7]  = 0.0f;
  f[8]  = min_x;  f[9]  = min_y;  f[10] = inv_w;  f[11] = inv_h;
  f[12] = b0;     f[13] = b1;     f[14] = b2;     f[15] = b3;
  f[16] = cxm[0]; f[17] = cxm[1]; f[18] = cxm[2]; f[19] = cxm[3];
  f[20] = cxa[0]; f[21] = cxa[1]; f[22] = cxa[2]; f[23] = cxa[3];
  f[24] = solid[0]; f[25] = solid[1]; f[26] = solid[2]; f[27] = solid[3];
  f[28] = cm_mat ? 1.0f : 0.0f; f[29] = (float)blend_mode; f[30] = 0.0f; f[31] = 0.0f;
  if (cm_mat) {
    f[32] = cm_mat[0];  f[33] = cm_mat[1];  f[34] = cm_mat[2];  f[35] = cm_mat[3];
    f[36] = cm_mat[5];  f[37] = cm_mat[6];  f[38] = cm_mat[7];  f[39] = cm_mat[8];
    f[40] = cm_mat[10]; f[41] = cm_mat[11]; f[42] = cm_mat[12]; f[43] = cm_mat[13];
    f[44] = cm_mat[15]; f[45] = cm_mat[16]; f[46] = cm_mat[17]; f[47] = cm_mat[18];
    f[48] = cm_mat[4] / 255.0f;  f[49] = cm_mat[9] / 255.0f;
    f[50] = cm_mat[14] / 255.0f; f[51] = cm_mat[19] / 255.0f;
  }
}

static void write_full_cover_uni(uint32_t off,
                                 float ma, float mb, float mc, float md, float mtx, float mty,
                                 float min_x, float min_y, float inv_w, float inv_h,
                                 const WgFillBatch *fb,
                                 const float cxm[4], const float cxa[4],
                                 const float *cm_mat, uint8_t blend_mode, const WgTex *gt) {
  write_solid_uni(off, ma, mb, mc, md, mtx, mty, min_x, min_y, inv_w, inv_h,
                  fb->bbox[0], fb->bbox[1], fb->bbox[2], fb->bbox[3],
                  cxm, cxa, fb->solid, cm_mat, blend_mode);
  float *f = (float *)(g_wg.uni_staging + off);
  f[52] = fb->inv_mat[0]; f[53] = fb->inv_mat[2]; f[54] = fb->inv_mat[4]; f[55] = 0.0f;
  f[56] = fb->inv_mat[1]; f[57] = fb->inv_mat[3]; f[58] = fb->inv_mat[5]; f[59] = 0.0f;
  f[60] = (float)fb->fill_kind; f[61] = (float)fb->spread_mode; f[62] = fb->focal; f[63] = (float)fb->stop_cnt;
  if (fb->fill_kind == 4u && gt && gt->used) {
    f[64] = 1.0f / (float)gt->w; f[65] = 1.0f / (float)gt->h; f[66] = (float)fb->bmp_clip; f[67] = 1.0f;
  } else {
    f[64] = 1.0f; f[65] = 1.0f; f[66] = (float)fb->bmp_clip; f[67] = 0.0f;
  }
  memcpy(f + 68, fb->grad_colors, 64u * sizeof(float));
  memcpy(f + 132, fb->grad_ratios, 16u * sizeof(float));
}

/* ---- Filter Group Pre-Scanner & Static Filter Cache ------------------------ */

typedef struct {
  bool     valid;
  size_t   end_filter_start;
  size_t   end_after_filter_end;
  bool     offscreen;
  bool     can_direct_cm;
  float    outer_single_cm[20];
  bool     has_cache_key;
  uint64_t cache_hash;
  uint32_t cache_stream_len;
  uint8_t  last_blend;
} WgFilterScan;

static inline uint64_t fnv1a_mix_u32(uint64_t h, uint32_t v) {
  h ^= (uint64_t)v;
  h *= 1099511628211ull;
  return h;
}

static WgFilterScan scan_filter_group(const uint8_t *cmd, size_t len, size_t start_pos,
                                      uint8_t active_blend, bool in_fstack,
                                      const WgExecCtx *ec) {
  WgFilterScan res;
  memset(&res, 0, sizeof(res));
  WgRd r = { cmd, len, start_pos };
  int depth = 1;
  uint32_t draw_cnt = 0u, blend_ops = 0u;
  bool has_nested = false, has_upload = false, has_s3d = false, has_mask = false, has_pop = false, has_missing = false;
  bool has_draw_yet = false, has_blend_after_draw = false, first_draw_alpha_safe = true;
  uint8_t last_blend = active_blend;
  float g_min_x = 1e30f, g_min_y = 1e30f, g_max_x = -1e30f, g_max_y = -1e30f;
  uint64_t h = 14695981039346656037ull;
  uint32_t outer_fcnt = 0u;
  bool has_single_cm = false;
  float outer_pad_x = 4.0f, outer_pad_y = 4.0f;
  bool outer_full = false;

  while (r.pos < r.len && depth > 0) {
    uint8_t op = wg_u8(&r);
    if (op == 0xFFu) return res;
    if (op == 1u) { r.pos += 4u; has_upload = true; }
    else if (op == 2u) { if (!wg_has(&r, 10u)) return res; r.pos += 6u; uint32_t bl = wg_u32(&r); r.pos += bl; has_upload = true; }
    else if (op == 3u) { if (!wg_has(&r, 14u)) return res; r.pos += 6u; uint32_t jl = wg_u32(&r), al = wg_u32(&r); r.pos += (size_t)jl + al; has_upload = true; }
    else if (op == 4u || op == 6u) { r.pos += 2u; has_upload = true; }
    else if (op == 5u) {
      has_upload = true;
      if (!wg_has(&r, 5u)) return res;
      r.pos += 3u;
      uint16_t lcnt = wg_u16(&r);
      for (uint16_t li = 0u; li < lcnt; li++) {
        uint16_t fcnt = wg_u16(&r);
        for (uint16_t fi = 0u; fi < fcnt; fi++) {
          if (!wg_has(&r, 54u)) return res;
          uint8_t scnt = r.p[r.pos + 3u];
          r.pos += 54u + (size_t)scnt * 5u;
          uint32_t tc = wg_u32(&r);
          r.pos += (size_t)tc * 48u;
        }
        uint16_t scnt2 = wg_u16(&r);
        for (uint16_t si = 0u; si < scnt2; si++) {
          r.pos += 4u;
          uint32_t tc = wg_u32(&r);
          r.pos += (size_t)tc * 24u;
        }
      }
    } else if (op == 7u) {
      if (!wg_has(&r, 60u)) return res;
      uint16_t cid = wg_u16(&r);
      (void)wg_u8(&r);
      uint8_t flags = wg_u8(&r);
      if (flags & 1u) has_mask = true;
      float ma = wg_f32(&r), mb = wg_f32(&r), mc = wg_f32(&r), md = wg_f32(&r), mtx = wg_f32(&r), mty = wg_f32(&r);
      r.pos += 32u; /* cxm + cxa */
      draw_cnt++;
      has_draw_yet = true;
      const WgShape *sh = &g_wg.shapes[cid];
      if (!sh->used) {
        has_missing = true;
        first_draw_alpha_safe = false;
      } else {
        if (draw_cnt == 1u) {
          first_draw_alpha_safe = (sh->layer_cnt == 1u &&
            ((uint32_t)sh->layers[0].fill_cnt + (uint32_t)sh->layers[0].stroke_cnt) <= 1u);
        } else {
          first_draw_alpha_safe = false;
        }
        h = fnv1a_mix_u32(h, sh->ver);
        for (uint16_t bi = 0u; bi < sh->bmp_cnt; bi++) {
          const WgTex *gt = &g_wg.textures[sh->bmp_ids[bi]];
          if (!gt->used) { has_missing = true; break; }
          h = fnv1a_mix_u32(h, gt->ver);
        }
        if (sh->min_x <= sh->max_x && sh->min_y <= sh->max_y) {
          float xs[4] = {
            ma * sh->min_x + mc * sh->min_y + mtx, ma * sh->max_x + mc * sh->min_y + mtx,
            ma * sh->max_x + mc * sh->max_y + mtx, ma * sh->min_x + mc * sh->max_y + mtx
          };
          float ys[4] = {
            mb * sh->min_x + md * sh->min_y + mty, mb * sh->max_x + md * sh->min_y + mty,
            mb * sh->max_x + md * sh->max_y + mty, mb * sh->min_x + md * sh->max_y + mty
          };
          float lo_x = xs[0], hi_x = xs[0], lo_y = ys[0], hi_y = ys[0];
          for (int k = 1; k < 4; k++) {
            if (xs[k] < lo_x) lo_x = xs[k];
            if (xs[k] > hi_x) hi_x = xs[k];
            if (ys[k] < lo_y) lo_y = ys[k];
            if (ys[k] > hi_y) hi_y = ys[k];
          }
          float pmin_x = (float)ec->vp_x + (lo_x - ec->min_x) * ec->sc;
          float pmax_x = (float)ec->vp_x + (hi_x - ec->min_x) * ec->sc;
          float pmin_y = (float)ec->vp_y + (lo_y - ec->min_y) * ec->sc;
          float pmax_y = (float)ec->vp_y + (hi_y - ec->min_y) * ec->sc;
          if (pmin_x < g_min_x) g_min_x = pmin_x;
          if (pmax_x > g_max_x) g_max_x = pmax_x;
          if (pmin_y < g_min_y) g_min_y = pmin_y;
          if (pmax_y > g_max_y) g_max_y = pmax_y;
        }
      }
    } else if (op == 8u) { r.pos += 1u; has_pop = true; }
    else if (op == 9u) {
      uint8_t bm = wg_u8(&r);
      last_blend = bm;
      if (has_draw_yet) has_blend_after_draw = true;
      blend_ops++;
    } else if (op == 10u) { r.pos += 1u; depth++; has_nested = true; }
    else if (op == 11u) {
      bool is_outer = (depth == 1);
      if (is_outer) res.end_filter_start = r.pos - 1u;
      uint8_t cnt = wg_u8(&r);
      if (is_outer) outer_fcnt = cnt;
      for (uint8_t fi = 0u; fi < cnt; fi++) {
        if (!wg_has(&r, 27u)) return res;
        uint8_t kind = wg_u8(&r);
        r.pos += 4u;
        float bx = wg_f32(&r), by = wg_f32(&r);
        r.pos += 4u;
        float dist = wg_f32(&r);
        r.pos += 4u;
        uint8_t passes = wg_u8(&r);
        (void)wg_u8(&r);
        if (kind == 4u) {
          if (!wg_has(&r, 80u)) return res;
          if (is_outer && cnt == 1u) {
            for (int mi = 0; mi < 20; mi++) res.outer_single_cm[mi] = wg_f32(&r);
            has_single_cm = true;
            if (fabsf(res.outer_single_cm[19]) > 0.5f) outer_full = true;
          } else {
            r.pos += 76u;
            float aoff = wg_f32(&r);
            if (fabsf(aoff) > 0.5f) outer_full = true;
          }
        } else if (kind == 5u) {
          if (!wg_has(&r, 10u)) return res;
          uint8_t mx = wg_u8(&r), my = wg_u8(&r);
          r.pos += 8u + (size_t)mx * (size_t)my * 4u;
          float cp = ceilf(3.0f * (ec->sc > 1.0f ? ec->sc : 1.0f));
          outer_pad_x += cp; outer_pad_y += cp;
        } else if (kind == 6u) {
          if (!wg_has(&r, 21u)) return res;
          uint16_t dtid = wg_u16(&r);
          r.pos += 19u;
          outer_full = true;
          if (dtid != 0u) {
            if (g_wg.textures[dtid].used) h = fnv1a_mix_u32(h, g_wg.textures[dtid].ver);
            else has_missing = true;
          }
        } else if (kind == 7u || kind == 8u) {
          uint8_t scnt = wg_u8(&r);
          r.pos += (size_t)scnt * 5u;
          int np = (passes < 1u) ? 1 : (passes > 3u ? 3 : (int)passes);
          float px = (bx > 0.25f) ? ceilf(fmaxf(bx * ec->sc, 3.0f)) * (float)np : 0.0f;
          float py = (by > 0.25f) ? ceilf(fmaxf(by * ec->sc, 3.0f)) * (float)np : 0.0f;
          float dp = ceilf(fabsf(dist * ec->sc));
          outer_pad_x += px + dp + 4.0f; outer_pad_y += py + dp + 4.0f;
        } else {
          int np = (passes < 1u) ? 1 : (passes > 3u ? 3 : (int)passes);
          float px = (bx > 0.25f) ? ceilf(fmaxf(bx * ec->sc, 3.0f)) * (float)np : 0.0f;
          float py = (by > 0.25f) ? ceilf(fmaxf(by * ec->sc, 3.0f)) * (float)np : 0.0f;
          float dp = (kind == 1u) ? 0.0f : ceilf(fabsf(dist * ec->sc));
          outer_pad_x += px + dp + 4.0f; outer_pad_y += py + dp + 4.0f;
        }
      }
      depth--;
      if (depth == 0) res.end_after_filter_end = r.pos;
    } else if (op == 12u) {
      uint32_t bl = wg_u32(&r);
      r.pos += bl;
      has_s3d = true;
    } else {
      return res;
    }
  }
  if (depth != 0 || res.end_after_filter_end == 0u) return res;

  res.valid = true;
  res.last_blend = last_blend;
  res.offscreen = !outer_full && !has_s3d && !has_upload && !has_mask && !has_pop && (
    draw_cnt == 0u ||
    (g_min_x <= g_max_x && g_min_y <= g_max_y &&
     (g_max_x + outer_pad_x <= 0.0f || g_min_x - outer_pad_x >= (float)ec->cw ||
      g_max_y + outer_pad_y <= 0.0f || g_min_y - outer_pad_y >= (float)ec->ch)));

  bool cm_alpha_unchanged = has_single_cm &&
    fabsf(res.outer_single_cm[15]) <= 1e-4f && fabsf(res.outer_single_cm[16]) <= 1e-4f &&
    fabsf(res.outer_single_cm[17]) <= 1e-4f && fabsf(res.outer_single_cm[18] - 1.0f) <= 1e-4f &&
    fabsf(res.outer_single_cm[19]) <= 1e-4f;
  res.can_direct_cm = !res.offscreen && outer_fcnt == 1u && has_single_cm &&
    fabsf(res.outer_single_cm[19]) <= 1e-4f && (first_draw_alpha_safe || cm_alpha_unchanged) &&
    draw_cnt == 1u && !has_nested && !has_upload && !has_s3d && !has_mask && !has_pop &&
    (blend_ops == 0u || (blend_ops == 1u && !has_blend_after_draw && !in_fstack));

  if (!res.offscreen && !res.can_direct_cm && !has_upload && !has_s3d && !has_missing && draw_cnt > 0u) {
    h = fnv1a_mix_u32(h, ec->cw); h = fnv1a_mix_u32(h, ec->ch);
    h = fnv1a_mix_u32(h, (uint32_t)ec->vp_x); h = fnv1a_mix_u32(h, (uint32_t)ec->vp_y);
    h = fnv1a_mix_u32(h, (uint32_t)ec->vp_w); h = fnv1a_mix_u32(h, (uint32_t)ec->vp_h);
    h = fnv1a_mix_u32(h, active_blend);
    h = fnv1a_mix_u32(h, (uint32_t)(int32_t)(ec->min_x * 16.0f));
    h = fnv1a_mix_u32(h, (uint32_t)(int32_t)(ec->min_y * 16.0f));
    h = fnv1a_mix_u32(h, (uint32_t)(int32_t)(ec->sc * 1024.0f));
    size_t q = start_pos;
    while (q + 4u <= res.end_after_filter_end) {
      uint32_t v = 0u;
      memcpy(&v, cmd + q, 4u);
      h = fnv1a_mix_u32(h, v);
      q += 4u;
    }
    while (q < res.end_after_filter_end) {
      h = fnv1a_mix_u32(h, cmd[q++]);
    }
    res.has_cache_key = true;
    res.cache_hash = h;
    res.cache_stream_len = (uint32_t)(res.end_after_filter_end - start_pos);
  }
  return res;
}

static WgFilterCacheEntry *find_filter_cache(uint64_t hash, uint32_t slen) {
  for (uint32_t i = 0u; i < WG_FILTER_CACHE_SLOTS; i++) {
    if (g_wg.fcache[i].used && g_wg.fcache[i].hash == hash && g_wg.fcache[i].stream_len == slen) {
      return &g_wg.fcache[i];
    }
  }
  return NULL;
}

static bool fcache_admit_second_hit(uint64_t hash, uint32_t slen) {
  for (uint32_t i = 0u; i < WG_SEEN_HASH_RING; i++) {
    if (g_wg.fcache_seen_hash[i] == hash && g_wg.fcache_seen_len[i] == slen) {
      return true;
    }
  }
  uint32_t idx = g_wg.fcache_seen_cursor++ & (WG_SEEN_HASH_RING - 1u);
  g_wg.fcache_seen_hash[idx] = hash;
  g_wg.fcache_seen_len[idx] = slen;
  return false;
}

static void store_filter_cache(WGPUCommandEncoder enc, uint64_t hash, uint32_t slen,
                               int pp_idx, WgRect rect, uint8_t comp_mode, uint8_t pclip) {
  if (rect.w <= 0 || rect.h <= 0) return;
  if (!fcache_admit_second_hit(hash, slen)) return;
  uint32_t bytes = (uint32_t)rect.w * (uint32_t)rect.h * 4u;
  if (bytes > WG_FILTER_CACHE_MAX_ENTRY) return;

  /* Evict oldest entries if over budget or table full */
  while (g_wg.fcache_bytes + bytes > WG_FILTER_CACHE_MAX_BYTES) {
    int old_i = -1;
    uint32_t min_f = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < WG_FILTER_CACHE_SLOTS; i++) {
      if (g_wg.fcache[i].used && g_wg.fcache[i].last_frame < min_f) {
        min_f = g_wg.fcache[i].last_frame;
        old_i = (int)i;
      }
    }
    if (old_i < 0) break;
    WgFilterCacheEntry *e = &g_wg.fcache[old_i];
    WG_SAFE_REL(wgpuBindGroupRelease, e->bg);
    defer_release_tex(e->tex, NULL);
    g_wg.fcache_bytes -= e->bytes;
    memset(e, 0, sizeof(*e));
  }

  int slot = -1;
  uint32_t min_f = 0xFFFFFFFFu;
  for (uint32_t i = 0u; i < WG_FILTER_CACHE_SLOTS; i++) {
    if (!g_wg.fcache[i].used) { slot = (int)i; break; }
    if (g_wg.fcache[i].hash == hash && g_wg.fcache[i].stream_len == slen) { slot = (int)i; break; }
    if (g_wg.fcache[i].last_frame < min_f) { min_f = g_wg.fcache[i].last_frame; slot = (int)i; }
  }
  if (slot < 0) return;

  WgFilterCacheEntry *e = &g_wg.fcache[slot];
  if (e->used) {
    WG_SAFE_REL(wgpuBindGroupRelease, e->bg);
    defer_release_tex(e->tex, NULL);
    g_wg.fcache_bytes -= e->bytes;
    memset(e, 0, sizeof(*e));
  }

  WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
  td.dimension = WGPUTextureDimension_2D;
  td.size.width = (uint32_t)rect.w;
  td.size.height = (uint32_t)rect.h;
  td.size.depthOrArrayLayers = 1u;
  td.format = WGPUTextureFormat_RGBA8Unorm;
  td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
  WGPUTexture tex = wgpuDeviceCreateTexture(g_wg.device, &td);
  if (!tex) return;

  WGPUTexelCopyTextureInfo src = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
  src.texture = g_wg.filter_pp[pp_idx].tex;
  src.origin.x = (uint32_t)rect.x;
  src.origin.y = (uint32_t)rect.y;
  WGPUTexelCopyTextureInfo dst = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
  dst.texture = tex;
  WGPUExtent3D ext = { (uint32_t)rect.w, (uint32_t)rect.h, 1u };
  wgpuCommandEncoderCopyTextureToTexture(enc, &src, &dst, &ext);

  WGPUTextureView view = wgpuTextureCreateView(tex, NULL);
  WGPUBindGroupEntry ents[2] = { WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT };
  ents[0].binding = 0u; ents[0].textureView = view;
  ents[1].binding = 1u; ents[1].sampler = g_wg.samp_near_clamp;
  WGPUBindGroupDescriptor bgd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
  bgd.layout = g_wg.bgl_tex1;
  bgd.entryCount = 2u;
  bgd.entries = ents;
  WGPUBindGroup bg = wgpuDeviceCreateBindGroup(g_wg.device, &bgd);
  wgpuTextureViewRelease(view);

  e->used = true;
  e->hash = hash;
  e->stream_len = slen;
  e->tex = tex;
  e->bg = bg;
  e->rect = rect;
  e->comp_mode = comp_mode;
  e->parent_clip_lvl = pclip;
  e->bytes = bytes;
  e->last_frame = g_wg.frame_no;
  g_wg.fcache_bytes += bytes;
}

/* ---- GPU Post-Process & Filter Chain Execution ----------------------------- */

static void draw_cached_filter(WgExecCtx *ec, WgFilterCacheEntry *e) {
  e->last_frame = g_wg.frame_no;
  uint32_t off = alloc_uni(ec, g_wg.post_stride);
  float *f = (float *)(g_wg.uni_staging + off);
  memset(f, 0, 32u);
  f[0] = (float)e->comp_mode;
  f[4] = ((float)e->rect.x / (float)ec->cw) * 2.0f - 1.0f;
  f[5] = 1.0f - ((float)e->rect.y / (float)ec->ch) * 2.0f;
  f[6] = ((float)(e->rect.x + e->rect.w) / (float)ec->cw) * 2.0f - 1.0f;
  f[7] = 1.0f - ((float)(e->rect.y + e->rect.h) / (float)ec->ch) * 2.0f;

  WGPURenderPassEncoder rp = ensure_active_pass(ec, true);
  wgpuRenderPassEncoderSetScissorRect(rp, 0u, 0u, ec->cw, ec->ch);
  WGPURenderPipeline pipe = get_draw_pipeline(4u, e->comp_mode, e->parent_clip_lvl > 0u);
  wgpuRenderPassEncoderSetPipeline(rp, pipe);
  if (e->parent_clip_lvl > 0u) wgpuRenderPassEncoderSetStencilReference(rp, (uint32_t)e->parent_clip_lvl << 1);
  wgpuRenderPassEncoderSetBindGroup(rp, 0u, g_wg.bg_post_uni, 1u, &off);
  wgpuRenderPassEncoderSetBindGroup(rp, 1u, e->bg, 0u, NULL);
  wgpuRenderPassEncoderDraw(rp, 6u, 1u, 0u, 0u);
}

static void run_post_pass(WgExecCtx *ec, int dst_pp, WGPURenderPipeline pipe,
                          uint32_t uni_off, WGPUBindGroup tex_bg, const WgRect *sc_rect) {
  WGPURenderPassColorAttachment ca = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
  ca.view = g_wg.filter_pp[dst_pp].view;
  ca.clearValue.r = 0.0; ca.clearValue.g = 0.0; ca.clearValue.b = 0.0; ca.clearValue.a = 0.0;
  ca.loadOp = sc_rect ? WGPULoadOp_Load : WGPULoadOp_Clear;
  ca.storeOp = WGPUStoreOp_Store;

  WGPURenderPassDescriptor rpd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
  rpd.colorAttachmentCount = 1u;
  rpd.colorAttachments = &ca;
  WGPURenderPassEncoder rp = wgpuCommandEncoderBeginRenderPass(ec->enc, &rpd);
  wgpuRenderPassEncoderSetViewport(rp, 0.0f, 0.0f, (float)ec->cw, (float)ec->ch, 0.0f, 1.0f);
  if (sc_rect) {
    wgpuRenderPassEncoderSetScissorRect(rp, (uint32_t)sc_rect->x, (uint32_t)sc_rect->y,
                                        (uint32_t)sc_rect->w, (uint32_t)sc_rect->h);
  } else {
    wgpuRenderPassEncoderSetScissorRect(rp, 0u, 0u, ec->cw, ec->ch);
  }
  wgpuRenderPassEncoderSetPipeline(rp, pipe);
  wgpuRenderPassEncoderSetBindGroup(rp, 0u, g_wg.bg_post_uni, 1u, &uni_off);
  wgpuRenderPassEncoderSetBindGroup(rp, 1u, tex_bg, 0u, NULL);
  wgpuRenderPassEncoderDraw(rp, 3u, 1u, 0u, 0u);
  wgpuRenderPassEncoderEnd(rp);
  wgpuRenderPassEncoderRelease(rp);
}

static void run_separable_blur(WgExecCtx *ec, int src_idx, int tmp_idx, int dst_idx,
                               float blur_x, float blur_y, uint8_t passes, const WgRect *sc_rect) {
  float step_x = (blur_x > 0.25f) ? fmaxf((blur_x * ec->sc) / 6.0f, 0.5f) / (float)ec->cw : 0.0f;
  float step_y = (blur_y > 0.25f) ? fmaxf((blur_y * ec->sc) / 6.0f, 0.5f) / (float)ec->ch : 0.0f;
  int np = (passes < 1u) ? 1 : (passes > 3u ? 3 : (int)passes);
  int in_idx = src_idx;
  for (int p = 0; p < np; p++) {
    uint32_t off_h = alloc_uni(ec, g_wg.post_stride);
    float *fh = (float *)(g_wg.uni_staging + off_h);
    fh[0] = step_x; fh[1] = 0.0f; fh[2] = 0.0f; fh[3] = 0.0f;
    run_post_pass(ec, tmp_idx, g_wg.pipe_blur, off_h, g_wg.filter_pp[in_idx].bg, sc_rect);

    uint32_t off_v = alloc_uni(ec, g_wg.post_stride);
    float *fv = (float *)(g_wg.uni_staging + off_v);
    fv[0] = 0.0f; fv[1] = step_y; fv[2] = 0.0f; fv[3] = 0.0f;
    run_post_pass(ec, dst_idx, g_wg.pipe_blur, off_v, g_wg.filter_pp[tmp_idx].bg, sc_rect);
    in_idx = dst_idx;
  }
}

static bool apply_filter_chain_and_composite(WgExecCtx *ec, const WgFilterFrame *fr,
                                             const WgFilterSpec *filters, uint32_t fcnt,
                                             WgRect *out_rect) {
  end_active_pass(ec);
  if (!fr->drawn_yet || fr->min_x > fr->max_x || fr->min_y > fr->max_y) {
    ec->cur_target_kind = fr->prev_target_kind;
    return false;
  }

  /* Resolve MSAA filter slot -> filter_pp[0] */
  {
    WGPURenderPassColorAttachment ca = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
    ca.view = g_wg.filter_msaa[fr->slot].color_view;
    ca.resolveTarget = g_wg.filter_pp[0].view;
    ca.loadOp = WGPULoadOp_Load;
    ca.storeOp = WGPUStoreOp_Discard;
    WGPURenderPassDescriptor rpd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
    rpd.colorAttachmentCount = 1u;
    rpd.colorAttachments = &ca;
    WGPURenderPassEncoder rp = wgpuCommandEncoderBeginRenderPass(ec->enc, &rpd);
    wgpuRenderPassEncoderEnd(rp);
    wgpuRenderPassEncoderRelease(rp);
  }

  bool full_screen = false;
  float pad_x = 4.0f, pad_y = 4.0f;
  for (uint32_t fi = 0u; fi < fcnt; fi++) {
    const WgFilterSpec *fl = &filters[fi];
    if (fl->kind == 4u) {
      if (fabsf(fl->matrix[19]) > 0.5f) full_screen = true;
    } else if (fl->kind == 5u) {
      float cp = ceilf(3.0f * (ec->sc > 1.0f ? ec->sc : 1.0f));
      pad_x += cp; pad_y += cp;
    } else if (fl->kind == 6u) {
      full_screen = true;
    } else {
      int np = (fl->passes < 1u) ? 1 : (fl->passes > 3u ? 3 : (int)fl->passes);
      float px = (fl->blur_x > 0.25f) ? ceilf(fmaxf(fl->blur_x * ec->sc, 3.0f)) * (float)np : 0.0f;
      float py = (fl->blur_y > 0.25f) ? ceilf(fmaxf(fl->blur_y * ec->sc, 3.0f)) * (float)np : 0.0f;
      float dp = (fl->kind == 1u) ? 0.0f : ceilf(fabsf(fl->distance * ec->sc));
      pad_x += px + dp + 4.0f;
      pad_y += py + dp + 4.0f;
    }
  }

  bool use_sc = false;
  WgRect work_rect = { 0, 0, (int32_t)ec->cw, (int32_t)ec->ch };
  if (!full_screen) {
    int32_t x0 = (int32_t)floorf(fr->min_x - pad_x);
    int32_t y0 = (int32_t)floorf(fr->min_y - pad_y);
    int32_t x1 = (int32_t)ceilf(fr->max_x + pad_x);
    int32_t y1 = (int32_t)ceilf(fr->max_y + pad_y);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int32_t)ec->cw) x1 = (int32_t)ec->cw;
    if (y1 > (int32_t)ec->ch) y1 = (int32_t)ec->ch;
    if (x1 <= x0 || y1 <= y0) {
      ec->cur_target_kind = fr->prev_target_kind;
      return false;
    }
    work_rect.x = x0; work_rect.y = y0;
    work_rect.w = x1 - x0; work_rect.h = y1 - y0;
    use_sc = (work_rect.w < (int32_t)ec->cw || work_rect.h < (int32_t)ec->ch);
  }
  const WgRect *sc_ptr = use_sc ? &work_rect : NULL;

  int cur = 0;
  for (uint32_t fi = 0u; fi < fcnt; fi++) {
    const WgFilterSpec *fl = &filters[fi];
    int tmp_a = (cur == 0) ? 1 : 0;
    int tmp_b = 2;

    if (fl->kind == 1u) {
      if (fl->blur_x > 0.25f || fl->blur_y > 0.25f) {
        run_separable_blur(ec, cur, tmp_b, tmp_a, fl->blur_x, fl->blur_y, fl->passes, sc_ptr);
        cur = tmp_a;
      }
    } else if (fl->kind == 0u || fl->kind == 2u || fl->kind == 3u) {
      if (fl->blur_x > 0.25f || fl->blur_y > 0.25f) {
        run_separable_blur(ec, cur, tmp_a, tmp_b, fl->blur_x, fl->blur_y, fl->passes, sc_ptr);
      } else {
        uint32_t off0 = alloc_uni(ec, g_wg.post_stride);
        float *f0 = (float *)(g_wg.uni_staging + off0);
        f0[0] = 0.0f; f0[1] = 0.0f; f0[2] = 0.0f; f0[3] = 0.0f;
        run_post_pass(ec, tmp_b, g_wg.pipe_blur, off0, g_wg.filter_pp[cur].bg, sc_ptr);
      }
      float dist_px = (fl->kind == 2u) ? 0.0f : (fl->distance * ec->sc);
      float off_u = (cosf(fl->angle_rad) * dist_px) / (float)ec->cw;
      float off_v = (sinf(fl->angle_rad) * dist_px) / (float)ec->ch;
      uint32_t off = alloc_uni(ec, g_wg.post_stride);
      float *f = (float *)(g_wg.uni_staging + off);
      f[0] = (float)fl->r / 255.0f; f[1] = (float)fl->g / 255.0f;
      f[2] = (float)fl->b / 255.0f; f[3] = (float)fl->a / 255.0f;
      f[4] = fl->strength; f[5] = off_u; f[6] = off_v; f[7] = (float)fl->kind;
      f[8] = (fl->flags & 1u) ? 1.0f : 0.0f;
      f[9] = (fl->flags & 2u) ? 1.0f : 0.0f;
      f[10] = (fl->flags & 4u) ? 1.0f : 0.0f;
      f[11] = 0.0f;
      run_post_pass(ec, tmp_a, g_wg.pipe_glow_shadow, off, g_wg.pair_bg[cur][tmp_b], sc_ptr);
      cur = tmp_a;
    } else if (fl->kind == 4u) {
      uint32_t off = alloc_uni(ec, g_wg.post_stride);
      float *f = (float *)(g_wg.uni_staging + off);
      f[0]  = fl->matrix[0];  f[1]  = fl->matrix[1];  f[2]  = fl->matrix[2];  f[3]  = fl->matrix[3];
      f[4]  = fl->matrix[5];  f[5]  = fl->matrix[6];  f[6]  = fl->matrix[7];  f[7]  = fl->matrix[8];
      f[8]  = fl->matrix[10]; f[9]  = fl->matrix[11]; f[10] = fl->matrix[12]; f[11] = fl->matrix[13];
      f[12] = fl->matrix[15]; f[13] = fl->matrix[16]; f[14] = fl->matrix[17]; f[15] = fl->matrix[18];
      f[16] = fl->matrix[4] / 255.0f;  f[17] = fl->matrix[9] / 255.0f;
      f[18] = fl->matrix[14] / 255.0f; f[19] = fl->matrix[19] / 255.0f;
      run_post_pass(ec, tmp_a, g_wg.pipe_color_matrix, off, g_wg.filter_pp[cur].bg, sc_ptr);
      cur = tmp_a;
    } else if (fl->kind == 5u) {
      float inv_div = (fabsf(fl->conv_div) > 1e-6f) ? (1.0f / fl->conv_div) : 1.0f;
      uint32_t off = alloc_uni(ec, g_wg.post_stride);
      float *f = (float *)(g_wg.uni_staging + off);
      memset(f, 0, g_wg.post_stride);
      f[0] = (float)fl->conv_x; f[1] = (float)fl->conv_y;
      f[2] = (fl->flags & 1u) ? 1.0f : 0.0f; f[3] = (fl->flags & 2u) ? 1.0f : 0.0f;
      f[4] = inv_div; f[5] = fl->conv_bias / 255.0f;
      f[6] = 1.0f / (float)ec->cw; f[7] = 1.0f / (float)ec->ch;
      f[8]  = (float)ec->vp_x / (float)ec->cw;
      f[9]  = (float)ec->vp_y / (float)ec->ch;
      f[10] = (float)(ec->vp_x + ec->vp_w) / (float)ec->cw;
      f[11] = (float)(ec->vp_y + ec->vp_h) / (float)ec->ch;
      f[12] = (float)fl->r / 255.0f; f[13] = (float)fl->g / 255.0f;
      f[14] = (float)fl->b / 255.0f; f[15] = (float)fl->a / 255.0f;
      int kn = (int)fl->conv_x * (int)fl->conv_y;
      if (kn > 25) kn = 25;
      for (int ki = 0; ki < kn; ki++) f[32 + ki] = fl->conv_k[ki];
      run_post_pass(ec, tmp_a, g_wg.pipe_convolution, off, g_wg.filter_pp[cur].bg, sc_ptr);
      cur = tmp_a;
    } else if (fl->kind == 6u) {
      const WgTex *mtex = (fl->disp_tex_id != 0u) ? &g_wg.textures[fl->disp_tex_id] : NULL;
      if (mtex && mtex->used) {
        uint32_t off = alloc_uni(ec, g_wg.post_stride);
        float *f = (float *)(g_wg.uni_staging + off);
        f[0] = ec->min_x; f[1] = ec->min_y; f[2] = ec->stage_w; f[3] = ec->stage_h;
        f[4] = (float)ec->vp_x / (float)ec->cw; f[5] = (float)ec->vp_y / (float)ec->ch;
        f[6] = (float)ec->vp_w / (float)ec->cw; f[7] = (float)ec->vp_h / (float)ec->ch;
        f[8] = fl->disp_mx; f[9] = fl->disp_my;
        f[10] = 1.0f / (float)mtex->w; f[11] = 1.0f / (float)mtex->h;
        f[12] = (fl->disp_sx * ec->sc) / (float)ec->cw;
        f[13] = (fl->disp_sy * ec->sc) / (float)ec->ch;
        f[14] = 0.0f; f[15] = 0.0f;
        f[16] = (float)fl->disp_cx; f[17] = (float)fl->disp_cy; f[18] = (float)fl->disp_mode; f[19] = 0.0f;
        f[20] = (float)fl->r / 255.0f; f[21] = (float)fl->g / 255.0f;
        f[22] = (float)fl->b / 255.0f; f[23] = (float)fl->a / 255.0f;

        WGPUBindGroupEntry ents[3] = {
          WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT
        };
        ents[0].binding = 0u; ents[0].textureView = g_wg.filter_pp[cur].view;
        ents[1].binding = 1u; ents[1].textureView = mtex->view;
        ents[2].binding = 2u; ents[2].sampler = g_wg.samp_lin_clamp;
        WGPUBindGroupDescriptor bgd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
        bgd.layout = g_wg.bgl_tex2;
        bgd.entryCount = 3u;
        bgd.entries = ents;
        WGPUBindGroup disp_bg = wgpuDeviceCreateBindGroup(g_wg.device, &bgd);
        run_post_pass(ec, tmp_a, g_wg.pipe_displacement, off, disp_bg, NULL);
        wgpuBindGroupRelease(disp_bg);
        cur = tmp_a;
      }
    } else if (fl->kind == 7u || fl->kind == 8u) {
      if (fl->blur_x > 0.25f || fl->blur_y > 0.25f) {
        run_separable_blur(ec, cur, tmp_a, tmp_b, fl->blur_x, fl->blur_y, fl->passes, sc_ptr);
      } else {
        uint32_t off0 = alloc_uni(ec, g_wg.post_stride);
        float *f0 = (float *)(g_wg.uni_staging + off0);
        f0[0] = 0.0f; f0[1] = 0.0f; f0[2] = 0.0f; f0[3] = 0.0f;
        run_post_pass(ec, tmp_b, g_wg.pipe_blur, off0, g_wg.filter_pp[cur].bg, sc_ptr);
      }
      float dist_px = fl->distance * ec->sc;
      float off_u = (cosf(fl->angle_rad) * dist_px) / (float)ec->cw;
      float off_v = (sinf(fl->angle_rad) * dist_px) / (float)ec->ch;
      uint32_t off = alloc_uni(ec, g_wg.post_stride);
      float *f = (float *)(g_wg.uni_staging + off);
      memset(f, 0, g_wg.post_stride);
      f[0] = (float)fl->r / 255.0f; f[1] = (float)fl->g / 255.0f;
      f[2] = (float)fl->b / 255.0f; f[3] = (float)fl->a / 255.0f;
      f[4] = fl->strength; f[5] = off_u; f[6] = off_v; f[7] = (float)fl->kind;
      f[8] = (fl->flags & 1u) ? 1.0f : 0.0f;
      f[9] = (fl->flags & 2u) ? 1.0f : 0.0f;
      f[10] = (fl->flags & 4u) ? 1.0f : 0.0f;
      f[11] = (float)fl->grad_cnt;
      memcpy(f + 32, fl->grad_colors, 32u * sizeof(float));
      memcpy(f + 64, fl->grad_ratios, 8u * sizeof(float));
      run_post_pass(ec, tmp_a, g_wg.pipe_gradient_filter, off, g_wg.pair_bg[cur][tmp_b], sc_ptr);
      cur = tmp_a;
    }
  }

  /* Composite back into parent target */
  ec->cur_target_kind = fr->prev_target_kind;
  uint8_t comp_mode = fr->composite_blend;
  if (fr->has_cache_key && fr->prev_target_kind < 0 && work_rect.w > 0 && work_rect.h > 0) {
    store_filter_cache(ec->enc, fr->cache_hash, fr->cache_stream_len, cur, work_rect, comp_mode, fr->parent_clip_lvl);
  }

  uint32_t comp_off = alloc_uni(ec, g_wg.post_stride);
  float *cf = (float *)(g_wg.uni_staging + comp_off);
  cf[0] = (float)comp_mode; cf[1] = 0.0f; cf[2] = 0.0f; cf[3] = 0.0f;
  WGPURenderPassEncoder rp = ensure_active_pass(ec, true);
  if (sc_ptr) {
    wgpuRenderPassEncoderSetScissorRect(rp, (uint32_t)sc_ptr->x, (uint32_t)sc_ptr->y,
                                        (uint32_t)sc_ptr->w, (uint32_t)sc_ptr->h);
  } else {
    wgpuRenderPassEncoderSetScissorRect(rp, 0u, 0u, ec->cw, ec->ch);
  }
  WGPURenderPipeline pipe = get_draw_pipeline(3u, comp_mode, fr->parent_clip_lvl > 0u);
  wgpuRenderPassEncoderSetPipeline(rp, pipe);
  if (fr->parent_clip_lvl > 0u) wgpuRenderPassEncoderSetStencilReference(rp, (uint32_t)fr->parent_clip_lvl << 1);
  wgpuRenderPassEncoderSetBindGroup(rp, 0u, g_wg.bg_post_uni, 1u, &comp_off);
  wgpuRenderPassEncoderSetBindGroup(rp, 1u, g_wg.filter_pp[cur].bg, 0u, NULL);
  wgpuRenderPassEncoderDraw(rp, 3u, 1u, 0u, 0u);
  wgpuRenderPassEncoderSetScissorRect(rp, 0u, 0u, ec->cw, ec->ch);

  if (out_rect) *out_rect = work_rect;
  return true;
}

/* ---- Stage3D `CF3D` v2 Execution (AGAL -> WGSL) ---------------------------- */

static bool ensure_s3d_vb_cap(uint32_t h) {
  if (h < g_wg.s3d_vb_cap) return true;
  uint32_t nc = g_wg.s3d_vb_cap ? g_wg.s3d_vb_cap : 16u;
  while (nc <= h) nc *= 2u;
  WgS3dVb *nv = (WgS3dVb *)realloc(g_wg.s3d_vbs, (size_t)nc * sizeof(WgS3dVb));
  if (!nv) return false;
  memset(nv + g_wg.s3d_vb_cap, 0, (size_t)(nc - g_wg.s3d_vb_cap) * sizeof(WgS3dVb));
  g_wg.s3d_vbs = nv; g_wg.s3d_vb_cap = nc;
  return true;
}

static bool ensure_s3d_ib_cap(uint32_t h) {
  if (h < g_wg.s3d_ib_cap) return true;
  uint32_t nc = g_wg.s3d_ib_cap ? g_wg.s3d_ib_cap : 16u;
  while (nc <= h) nc *= 2u;
  WgS3dIb *nv = (WgS3dIb *)realloc(g_wg.s3d_ibs, (size_t)nc * sizeof(WgS3dIb));
  if (!nv) return false;
  memset(nv + g_wg.s3d_ib_cap, 0, (size_t)(nc - g_wg.s3d_ib_cap) * sizeof(WgS3dIb));
  g_wg.s3d_ibs = nv; g_wg.s3d_ib_cap = nc;
  return true;
}

static bool ensure_s3d_tex_cap(uint32_t h) {
  if (h < g_wg.s3d_tex_cap) return true;
  uint32_t nc = g_wg.s3d_tex_cap ? g_wg.s3d_tex_cap : 16u;
  while (nc <= h) nc *= 2u;
  WgS3dTex *nv = (WgS3dTex *)realloc(g_wg.s3d_texs, (size_t)nc * sizeof(WgS3dTex));
  if (!nv) return false;
  memset(nv + g_wg.s3d_tex_cap, 0, (size_t)(nc - g_wg.s3d_tex_cap) * sizeof(WgS3dTex));
  g_wg.s3d_texs = nv; g_wg.s3d_tex_cap = nc;
  return true;
}

static bool ensure_s3d_prog_cap(uint32_t h) {
  if (h < g_wg.s3d_prog_cap) return true;
  uint32_t nc = g_wg.s3d_prog_cap ? g_wg.s3d_prog_cap : 16u;
  while (nc <= h) nc *= 2u;
  WgS3dProg *nv = (WgS3dProg *)realloc(g_wg.s3d_progs, (size_t)nc * sizeof(WgS3dProg));
  if (!nv) return false;
  memset(nv + g_wg.s3d_prog_cap, 0, (size_t)(nc - g_wg.s3d_prog_cap) * sizeof(WgS3dProg));
  g_wg.s3d_progs = nv; g_wg.s3d_prog_cap = nc;
  return true;
}

static void execute_stage3d_stream(WgExecCtx *ec, const uint8_t *stream, size_t stream_len) {
  if (!stream || stream_len < 21u) return;
  WgRd sr = { stream, stream_len, 0u };
  uint32_t magic = wg_u32(&sr);
  uint16_t ver = wg_u16(&sr);
  (void)wg_u16(&sr); /* flags */
  if (magic != 0x44334643u || (ver != 1u && ver != 2u)) return;
  uint32_t back_w = wg_u32(&sr); if (back_w == 0u) back_w = 1u;
  uint32_t back_h = wg_u32(&sr); if (back_h == 0u) back_h = 1u;
  (void)wg_u32(&sr); /* antiAlias */
  bool enable_depth = wg_u8(&sr) != 0u;

  while (sr.pos < sr.len) {
    uint8_t op = wg_u8(&sr);
    if (op == 0xFFu) break;

    if (op == 1u) { /* S3D_CMD_UPLOAD_VB */
      uint32_t h = wg_u32(&sr), nv = wg_u32(&sr), d32 = wg_u32(&sr), flen = wg_u32(&sr);
      size_t bytes = (size_t)flen * 4u;
      if (!wg_has(&sr, bytes)) break;
      if (ensure_s3d_vb_cap(h)) {
        WgS3dVb *e = &g_wg.s3d_vbs[h];
        uint32_t bsz = (bytes < 4u) ? 4u : (uint32_t)bytes;
        if (!e->buf || e->byte_size < bsz || e->last_used_frame == g_wg.frame_no) {
          if (e->buf) defer_release_buf(e->buf);
          WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
          bd.size = bsz;
          bd.usage = WGPUBufferUsage_Vertex | WGPUBufferUsage_CopyDst;
          e->buf = wgpuDeviceCreateBuffer(g_wg.device, &bd);
          e->byte_size = bsz;
          e->last_used_frame = 0u;
        }
        e->alive = (e->buf != NULL);
        e->num_verts = nv;
        e->data32_per_vert = d32;
        if (e->buf && bytes > 0u) wgpuQueueWriteBuffer(g_wg.queue, e->buf, 0u, sr.p + sr.pos, bytes);
      }
      sr.pos += bytes;
    } else if (op == 2u) { /* S3D_CMD_UPLOAD_IB */
      uint32_t h = wg_u32(&sr), nidx = wg_u32(&sr);
      size_t raw_bytes = (size_t)nidx * 2u;
      if (!wg_has(&sr, raw_bytes)) break;
      if (ensure_s3d_ib_cap(h)) {
        uint32_t padded = (nidx < 2u) ? 2u : ((nidx + 1u) & ~1u);
        uint32_t bsz = padded * 2u;
        WgS3dIb *e = &g_wg.s3d_ibs[h];
        if (!e->buf || e->byte_size < bsz || e->last_used_frame == g_wg.frame_no) {
          if (e->buf) defer_release_buf(e->buf);
          WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
          bd.size = bsz;
          bd.usage = WGPUBufferUsage_Index | WGPUBufferUsage_CopyDst;
          e->buf = wgpuDeviceCreateBuffer(g_wg.device, &bd);
          e->byte_size = bsz;
          e->last_used_frame = 0u;
        }
        e->alive = (e->buf != NULL);
        e->num_indices = nidx;
        if (e->buf && nidx > 0u) {
          uint16_t *tmp = (uint16_t *)calloc(padded, sizeof(uint16_t));
          if (tmp) {
            memcpy(tmp, sr.p + sr.pos, raw_bytes);
            wgpuQueueWriteBuffer(g_wg.queue, e->buf, 0u, tmp, bsz);
            free(tmp);
          }
        }
      }
      sr.pos += raw_bytes;
    } else if (op == 3u) { /* S3D_CMD_UPLOAD_TEX */
      uint32_t h = wg_u32(&sr), tw = wg_u32(&sr), th = wg_u32(&sr);
      uint8_t fmt = wg_u8(&sr);
      uint32_t blen = wg_u32(&sr);
      if (!wg_has(&sr, blen)) break;
      if (tw > 0u && th > 0u && (size_t)blen >= (size_t)tw * (size_t)th * 4u && ensure_s3d_tex_cap(h)) {
        const uint8_t *raw = sr.p + sr.pos;
        uint8_t *swz = NULL;
        const uint8_t *px = raw;
        size_t need = (size_t)tw * (size_t)th * 4u;
        if (fmt == 0u) {
          swz = (uint8_t *)malloc(need);
          if (swz) {
            for (size_t i = 0u; i < need; i += 4u) {
              swz[i + 0u] = raw[i + 2u]; swz[i + 1u] = raw[i + 1u];
              swz[i + 2u] = raw[i + 0u]; swz[i + 3u] = raw[i + 3u];
            }
            px = swz;
          }
        }
        WgS3dTex *e = &g_wg.s3d_texs[h];
        if (e->tex || e->view) defer_release_tex(e->tex, e->view);
        WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
        td.dimension = WGPUTextureDimension_2D;
        td.size.width = tw; td.size.height = th; td.size.depthOrArrayLayers = 1u;
        td.format = WGPUTextureFormat_RGBA8Unorm;
        td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
        e->tex = wgpuDeviceCreateTexture(g_wg.device, &td);
        if (e->tex) {
          WGPUTexelCopyTextureInfo dst = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
          dst.texture = e->tex;
          WGPUTexelCopyBufferLayout ly = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
          ly.bytesPerRow = tw * 4u; ly.rowsPerImage = th;
          WGPUExtent3D ext = { tw, th, 1u };
          wgpuQueueWriteTexture(g_wg.queue, &dst, px, need, &ly, &ext);
          e->view = wgpuTextureCreateView(e->tex, NULL);
          e->alive = true; e->w = tw; e->h = th; e->format = fmt; e->ver = ++g_wg.resource_ver;
        }
        free(swz);
      }
      sr.pos += blen;
    } else if (op == 4u) { /* S3D_CMD_UPLOAD_PROG */
      uint32_t h = wg_u32(&sr);
      (void)wg_u32(&sr); (void)wg_u32(&sr); /* vsVer, fsVer */
      uint32_t vsh_l = wg_u32(&sr); if (!wg_has(&sr, vsh_l)) break; sr.pos += vsh_l;
      uint32_t fsh_l = wg_u32(&sr); if (!wg_has(&sr, fsh_l)) break; sr.pos += fsh_l;
      uint32_t vsg_l = wg_u32(&sr); if (!wg_has(&sr, vsg_l)) break; sr.pos += vsg_l;
      uint32_t fsg_l = wg_u32(&sr); if (!wg_has(&sr, fsg_l)) break; sr.pos += fsg_l;

      const char *vs_wgsl = NULL; uint32_t vsw_l = 0u;
      const char *fs_wgsl = NULL; uint32_t fsw_l = 0u;
      uint32_t attrs_mask = 0u, samp_mask = 0u;
      uint8_t scnt = 0u;
      WgS3dSamplerMeta smps[16];
      if (ver >= 2u) {
        vsw_l = wg_u32(&sr); if (!wg_has(&sr, vsw_l)) break; vs_wgsl = (const char *)(sr.p + sr.pos); sr.pos += vsw_l;
        fsw_l = wg_u32(&sr); if (!wg_has(&sr, fsw_l)) break; fs_wgsl = (const char *)(sr.p + sr.pos); sr.pos += fsw_l;
        attrs_mask = wg_u32(&sr);
        samp_mask = wg_u32(&sr);
        scnt = wg_u8(&sr);
        if (!wg_has(&sr, (size_t)scnt * 5u)) break;
        for (uint8_t si = 0u; si < scnt; si++) {
          uint8_t sl = wg_u8(&sr), dm = wg_u8(&sr), wr = wg_u8(&sr), fl = wg_u8(&sr), mp = wg_u8(&sr);
          if (si < 16u) { smps[si].slot = sl; smps[si].dim = dm; smps[si].wrap = wr; smps[si].filter = fl; smps[si].mipmap = mp; }
        }
        if (scnt > 16u) scnt = 16u;
      }
      if (vs_wgsl && vsw_l > 0u && fs_wgsl && fsw_l > 0u && ensure_s3d_prog_cap(h)) {
        WgS3dProg *pr = &g_wg.s3d_progs[h];
        WG_SAFE_REL(wgpuBindGroupRelease, pr->last_tex_bg);
        if (pr->bgl_tex) {
          WG_SAFE_REL(wgpuPipelineLayoutRelease, pr->pipe_layout);
          WG_SAFE_REL(wgpuBindGroupLayoutRelease, pr->bgl_tex);
        }
        WG_SAFE_REL(wgpuShaderModuleRelease, pr->vs_mod);
        WG_SAFE_REL(wgpuShaderModuleRelease, pr->fs_mod);
        memset(pr, 0, sizeof(*pr));

        pr->vs_mod = create_wgsl_module("cf_s3d_vs", vs_wgsl, vsw_l);
        pr->fs_mod = create_wgsl_module("cf_s3d_fs", fs_wgsl, fsw_l);
        pr->used_attrs_mask = attrs_mask;
        pr->used_samplers_mask = samp_mask;
        pr->sampler_cnt = scnt;
        if (scnt > 0u) {
          memcpy(pr->samplers, smps, scnt * sizeof(WgS3dSamplerMeta));
          WGPUBindGroupLayoutEntry ents[32];
          for (uint8_t si = 0u; si < scnt; si++) {
            ents[si * 2u] = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
            ents[si * 2u].binding = (uint32_t)smps[si].slot * 2u;
            ents[si * 2u].visibility = WGPUShaderStage_Fragment;
            ents[si * 2u].texture.sampleType = WGPUTextureSampleType_Float;
            ents[si * 2u].texture.viewDimension = (smps[si].dim == 1u) ? WGPUTextureViewDimension_Cube
              : ((smps[si].dim == 2u) ? WGPUTextureViewDimension_3D : WGPUTextureViewDimension_2D);

            ents[si * 2u + 1u] = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
            ents[si * 2u + 1u].binding = (uint32_t)smps[si].slot * 2u + 1u;
            ents[si * 2u + 1u].visibility = WGPUShaderStage_Fragment;
            ents[si * 2u + 1u].sampler.type = WGPUSamplerBindingType_Filtering;
          }
          WGPUBindGroupLayoutDescriptor bgld = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
          bgld.entryCount = (size_t)scnt * 2u;
          bgld.entries = ents;
          pr->bgl_tex = wgpuDeviceCreateBindGroupLayout(g_wg.device, &bgld);

          WGPUBindGroupLayout bgls[2] = { g_wg.bgl_s3d_consts, pr->bgl_tex };
          WGPUPipelineLayoutDescriptor pld = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
          pld.bindGroupLayoutCount = 2u;
          pld.bindGroupLayouts = bgls;
          pr->pipe_layout = wgpuDeviceCreatePipelineLayout(g_wg.device, &pld);
        } else {
          pr->pipe_layout = g_wg.pl_s3d_notex;
        }
        pr->ver = ++g_wg.resource_ver;
        pr->alive = (pr->vs_mod != NULL && pr->fs_mod != NULL);
      }
    } else if (op == 5u) { /* S3D_CMD_CLEAR */
      float cr = wg_f32(&sr), cg = wg_f32(&sr), cb = wg_f32(&sr), ca_f = wg_f32(&sr);
      float cdepth = wg_f32(&sr);
      uint32_t cstencil = wg_u32(&sr);
      uint8_t cmask = wg_u8(&sr);

      end_active_pass(ec);
      WGPURenderPassColorAttachment ca = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
      WGPURenderPassDepthStencilAttachment dsa = WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
      if (ec->cur_target_kind < 0) {
        bool first = !ec->main_inited;
        ec->main_inited = true;
        ca.view = g_wg.msaa_color_view;
        if (cmask & 1u) { ca.clearValue.r = cr; ca.clearValue.g = cg; ca.clearValue.b = cb; ca.clearValue.a = ca_f; }
        else ca.clearValue = ec->main_clear_color;
        ca.loadOp = ((cmask & 1u) || first) ? WGPULoadOp_Clear : WGPULoadOp_Load;
        ca.storeOp = WGPUStoreOp_Store;
        dsa.view = g_wg.msaa_ds_view;
        dsa.depthClearValue = (cmask & 2u) ? cdepth : 1.0f;
        dsa.depthLoadOp = ((cmask & 2u) || first) ? WGPULoadOp_Clear : WGPULoadOp_Load;
        dsa.depthStoreOp = WGPUStoreOp_Store;
        dsa.stencilClearValue = (cmask & 4u) ? (cstencil & 0xFFu) : 0u;
        dsa.stencilLoadOp = ((cmask & 4u) || first) ? WGPULoadOp_Clear : WGPULoadOp_Load;
        dsa.stencilStoreOp = WGPUStoreOp_Store;
      } else {
        WgFilterFrame *fr = &ec->fstack[ec->fdepth - 1];
        WgFilterMsaaSlot *sl = &g_wg.filter_msaa[fr->slot];
        bool first = !fr->pass_inited;
        fr->pass_inited = true;
        ca.view = sl->color_view;
        if (cmask & 1u) { ca.clearValue.r = cr; ca.clearValue.g = cg; ca.clearValue.b = cb; ca.clearValue.a = ca_f; }
        else { ca.clearValue.r = 0.0; ca.clearValue.g = 0.0; ca.clearValue.b = 0.0; ca.clearValue.a = 0.0; }
        ca.loadOp = ((cmask & 1u) || first) ? WGPULoadOp_Clear : WGPULoadOp_Load;
        ca.storeOp = WGPUStoreOp_Store;
        dsa.view = sl->ds_view;
        dsa.depthClearValue = (cmask & 2u) ? cdepth : 1.0f;
        dsa.depthLoadOp = ((cmask & 2u) || first) ? WGPULoadOp_Clear : WGPULoadOp_Load;
        dsa.depthStoreOp = WGPUStoreOp_Store;
        dsa.stencilClearValue = fr->init_stencil_val;
        dsa.stencilLoadOp = first ? WGPULoadOp_Clear : WGPULoadOp_Load;
        dsa.stencilStoreOp = WGPUStoreOp_Store;
      }
      WGPURenderPassDescriptor rpd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
      rpd.colorAttachmentCount = 1u;
      rpd.colorAttachments = &ca;
      rpd.depthStencilAttachment = &dsa;
      ec->pass = wgpuCommandEncoderBeginRenderPass(ec->enc, &rpd);
      wgpuRenderPassEncoderSetViewport(ec->pass, (float)ec->vp_x, (float)ec->vp_y, (float)ec->vp_w, (float)ec->vp_h, 0.0f, 1.0f);
      wgpuRenderPassEncoderSetScissorRect(ec->pass, 0u, 0u, ec->cw, ec->ch);
      ec->cur_pass_vp_full = false;
    } else if (op == 6u) { /* S3D_CMD_DRAW */
      uint32_t prog_h = wg_u32(&sr), ib_h = wg_u32(&sr), first_idx = wg_u32(&sr), num_tris = wg_u32(&sr);
      uint8_t d_cmp = wg_u8(&sr), d_mask = wg_u8(&sr), cull = wg_u8(&sr);
      uint8_t s_bl = wg_u8(&sr), d_bl = wg_u8(&sr), sc_en = wg_u8(&sr);
      int32_t sc_x = wg_i32(&sr), sc_y = wg_i32(&sr), sc_w = wg_i32(&sr), sc_h = wg_i32(&sr);

      uint8_t attr_cnt = wg_u8(&sr);
      struct { bool active; uint32_t vb_h; uint32_t off; uint8_t fmt; } attrs[8];
      memset(attrs, 0, sizeof(attrs));
      for (uint8_t ai = 0u; ai < attr_cnt; ai++) {
        bool act = wg_u8(&sr) != 0u;
        uint32_t vbh = wg_u32(&sr), boff = wg_u32(&sr);
        uint8_t fmt = wg_u8(&sr);
        if (ai < 8u) { attrs[ai].active = act; attrs[ai].vb_h = vbh; attrs[ai].off = boff; attrs[ai].fmt = fmt; }
      }

      uint8_t tex_cnt = wg_u8(&sr);
      uint32_t tex_slots[16];
      for (uint8_t ti = 0u; ti < 16u; ti++) tex_slots[ti] = 0xFFFFFFFFu;
      for (uint8_t ti = 0u; ti < tex_cnt; ti++) {
        uint32_t th = wg_u32(&sr);
        if (ti < 16u) tex_slots[ti] = th;
      }

      uint16_t vc_len = wg_u16(&sr);
      size_t vc_bytes = (size_t)vc_len * 4u;
      if (!wg_has(&sr, vc_bytes)) break;
      const uint8_t *vc_ptr = sr.p + sr.pos;
      sr.pos += vc_bytes;

      uint16_t fc_len = wg_u16(&sr);
      size_t fc_bytes = (size_t)fc_len * 4u;
      if (!wg_has(&sr, fc_bytes)) break;
      const uint8_t *fc_ptr = sr.p + sr.pos;
      sr.pos += fc_bytes;

      if (prog_h >= g_wg.s3d_prog_cap || !g_wg.s3d_progs[prog_h].alive ||
          ib_h >= g_wg.s3d_ib_cap || !g_wg.s3d_ibs[ib_h].alive ||
          num_tris == 0u || cull == 3u) continue;

      int32_t gx0 = 0, gy0 = 0, gx1 = (int32_t)ec->cw, gy1 = (int32_t)ec->ch;
      if (sc_en) {
        if (sc_w <= 0 || sc_h <= 0) continue;
        float sx = (float)ec->vp_w / (float)back_w;
        float sy = (float)ec->vp_h / (float)back_h;
        gx0 = ec->vp_x + (int32_t)lroundf((float)sc_x * sx);
        gy0 = ec->vp_y + (int32_t)lroundf((float)sc_y * sy);
        gx1 = ec->vp_x + (int32_t)lroundf((float)(sc_x + sc_w) * sx);
        gy1 = ec->vp_y + (int32_t)lroundf((float)(sc_y + sc_h) * sy);
        if (gx0 < 0) gx0 = 0;
        if (gy0 < 0) gy0 = 0;
        if (gx1 > (int32_t)ec->cw) gx1 = (int32_t)ec->cw;
        if (gy1 > (int32_t)ec->ch) gy1 = (int32_t)ec->ch;
        if (gx1 <= gx0 || gy1 <= gy0) continue;
      }

      WgS3dProg *pr = &g_wg.s3d_progs[prog_h];
      WgS3dIb *ib = &g_wg.s3d_ibs[ib_h];

      /* Group shader-consumed vertex attributes by VB handle */
      struct { uint32_t vb_h; uint32_t stride; WGPUVertexAttribute a[8]; uint32_t acnt; uint8_t fmts[8]; } grps[8];
      uint32_t gcnt = 0u;
      WGPUVertexAttribute dummy_a[8];
      uint32_t dummy_cnt = 0u;

      for (uint32_t loc = 0u; loc < 8u; loc++) {
        if ((pr->used_attrs_mask & (1u << loc)) == 0u) continue;
        bool bound = (loc < attr_cnt && attrs[loc].active &&
                      attrs[loc].vb_h < g_wg.s3d_vb_cap &&
                      g_wg.s3d_vbs[attrs[loc].vb_h].alive &&
                      g_wg.s3d_vbs[attrs[loc].vb_h].data32_per_vert > 0u);
        if (bound) {
          uint32_t vbh = attrs[loc].vb_h;
          uint32_t stride = g_wg.s3d_vbs[vbh].data32_per_vert * 4u;
          int gi = -1;
          for (uint32_t k = 0u; k < gcnt; k++) {
            if (grps[k].vb_h == vbh && grps[k].stride == stride) { gi = (int)k; break; }
          }
          if (gi < 0) {
            gi = (int)gcnt++;
            grps[gi].vb_h = vbh; grps[gi].stride = stride; grps[gi].acnt = 0u;
          }
          uint32_t ai = grps[gi].acnt++;
          grps[gi].a[ai] = WGPU_VERTEX_ATTRIBUTE_INIT;
          grps[gi].a[ai].shaderLocation = loc;
          grps[gi].a[ai].offset = (uint64_t)attrs[loc].off * 4u;
          grps[gi].a[ai].format = map_s3d_vbfmt(attrs[loc].fmt);
          grps[gi].fmts[ai] = attrs[loc].fmt;
        } else {
          dummy_a[dummy_cnt] = WGPU_VERTEX_ATTRIBUTE_INIT;
          dummy_a[dummy_cnt].shaderLocation = loc;
          dummy_a[dummy_cnt].offset = 0u;
          dummy_a[dummy_cnt].format = WGPUVertexFormat_Float32x4;
          dummy_cnt++;
        }
      }

      WGPUVertexBufferLayout vbls[9];
      WGPUBuffer vb_binds[9];
      uint32_t vb_cnt = 0u;
      uint64_t kh = 14695981039346656037ull;
      kh = fnv1a_mix_u32(kh, pr->ver);
      kh = fnv1a_mix_u32(kh, (uint32_t)(enable_depth ? 1u : 0u) | ((uint32_t)d_cmp << 1) |
                             ((uint32_t)(d_mask ? 1u : 0u) << 5) | ((uint32_t)cull << 6) |
                             ((uint32_t)s_bl << 8) | ((uint32_t)d_bl << 12));
      for (uint32_t k = 0u; k < gcnt; k++) {
        vbls[vb_cnt] = WGPU_VERTEX_BUFFER_LAYOUT_INIT;
        vbls[vb_cnt].arrayStride = grps[k].stride;
        vbls[vb_cnt].stepMode = WGPUVertexStepMode_Vertex;
        vbls[vb_cnt].attributeCount = grps[k].acnt;
        vbls[vb_cnt].attributes = grps[k].a;
        vb_binds[vb_cnt] = g_wg.s3d_vbs[grps[k].vb_h].buf;
        g_wg.s3d_vbs[grps[k].vb_h].last_used_frame = g_wg.frame_no;
        vb_cnt++;
        kh = fnv1a_mix_u32(kh, grps[k].stride);
        for (uint32_t ai = 0u; ai < grps[k].acnt; ai++) {
          kh = fnv1a_mix_u32(kh, grps[k].a[ai].shaderLocation | ((uint32_t)grps[k].fmts[ai] << 4) |
                                 ((uint32_t)grps[k].a[ai].offset << 8));
        }
      }
      if (dummy_cnt > 0u) {
        vbls[vb_cnt] = WGPU_VERTEX_BUFFER_LAYOUT_INIT;
        vbls[vb_cnt].arrayStride = 0u;
        vbls[vb_cnt].stepMode = WGPUVertexStepMode_Instance;
        vbls[vb_cnt].attributeCount = dummy_cnt;
        vbls[vb_cnt].attributes = dummy_a;
        vb_binds[vb_cnt] = g_wg.s3d_dummy_vb;
        vb_cnt++;
        kh = fnv1a_mix_u32(kh, 0xD0000000u | dummy_cnt);
      }

      WGPURenderPipeline pipe = NULL;
      int free_slot = -1;
      for (uint32_t pi = 0u; pi < WG_S3D_MAX_PIPES; pi++) {
        if (g_wg.s3d_pipes[pi].used && g_wg.s3d_pipes[pi].key_hash == kh && g_wg.s3d_pipes[pi].prog_ver == pr->ver) {
          pipe = g_wg.s3d_pipes[pi].pipe;
          break;
        }
        if (!g_wg.s3d_pipes[pi].used && free_slot < 0) free_slot = (int)pi;
      }
      if (!pipe) {
        WGPUBlendState bs = WGPU_BLEND_STATE_INIT;
        bs.color.operation = WGPUBlendOperation_Add;
        bs.color.srcFactor = map_s3d_blend_color(s_bl);
        bs.color.dstFactor = map_s3d_blend_color(d_bl);
        bs.alpha.operation = WGPUBlendOperation_Add;
        bs.alpha.srcFactor = map_s3d_blend_alpha(s_bl);
        bs.alpha.dstFactor = map_s3d_blend_alpha(d_bl);

        WGPUColorTargetState target = WGPU_COLOR_TARGET_STATE_INIT;
        target.format = WGPUTextureFormat_RGBA8Unorm;
        target.blend = &bs;
        target.writeMask = WGPUColorWriteMask_All;

        WGPUFragmentState frag = WGPU_FRAGMENT_STATE_INIT;
        frag.module = pr->fs_mod;
        frag.entryPoint = wg_sv("fs_main");
        frag.targetCount = 1u;
        frag.targets = &target;

        WGPUDepthStencilState ds = WGPU_DEPTH_STENCIL_STATE_INIT;
        ds.format = WGPUTextureFormat_Depth24PlusStencil8;
        ds.depthWriteEnabled = (enable_depth && d_mask) ? WGPUOptionalBool_True : WGPUOptionalBool_False;
        ds.depthCompare = enable_depth ? map_s3d_compare(d_cmp) : WGPUCompareFunction_Always;
        ds.stencilReadMask = 0u;
        ds.stencilWriteMask = 0u;

        WGPURenderPipelineDescriptor pd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
        pd.layout = pr->pipe_layout;
        pd.vertex.module = pr->vs_mod;
        pd.vertex.entryPoint = wg_sv("vs_main");
        pd.vertex.bufferCount = vb_cnt;
        pd.vertex.buffers = vbls;
        pd.primitive.topology = WGPUPrimitiveTopology_TriangleList;
        pd.primitive.frontFace = WGPUFrontFace_CW;
        pd.primitive.cullMode = (cull == 1u) ? WGPUCullMode_Back : ((cull == 2u) ? WGPUCullMode_Front : WGPUCullMode_None);
        pd.depthStencil = &ds;
        pd.multisample.count = WG_SAMPLE_COUNT;
        pd.fragment = &frag;
        pipe = wgpuDeviceCreateRenderPipeline(g_wg.device, &pd);
        if (!pipe) continue;
        if (free_slot < 0) {
          free_slot = (int)(g_wg.s3d_pipe_cursor % WG_S3D_MAX_PIPES);
          g_wg.s3d_pipe_cursor++;
          WG_SAFE_REL(wgpuRenderPipelineRelease, g_wg.s3d_pipes[free_slot].pipe);
        }
        g_wg.s3d_pipes[free_slot].used = true;
        g_wg.s3d_pipes[free_slot].key_hash = kh;
        g_wg.s3d_pipes[free_slot].prog_ver = pr->ver;
        g_wg.s3d_pipes[free_slot].pipe = pipe;
      }

      uint32_t base_off = alloc_uni(ec, g_wg.s3d_vc_stride + g_wg.s3d_fc_stride);
      uint32_t vc_off = base_off;
      uint32_t fc_off = base_off + g_wg.s3d_vc_stride;
      memset(g_wg.uni_staging + vc_off, 0, 4096u);
      size_t vc_cp = (vc_bytes < 4000u) ? vc_bytes : 4000u;
      if (vc_cp > 0u) memcpy(g_wg.uni_staging + vc_off, vc_ptr, vc_cp);
      memset(g_wg.uni_staging + fc_off, 0, 1024u);
      size_t fc_cp = (fc_bytes < 1024u) ? fc_bytes : 1024u;
      if (fc_cp > 0u) memcpy(g_wg.uni_staging + fc_off, fc_ptr, fc_cp);

      WGPUBindGroup tex_bg = NULL;
      if (pr->bgl_tex && pr->sampler_cnt > 0u) {
        uint64_t thash = 14695981039346656037ull;
        for (uint8_t si = 0u; si < pr->sampler_cnt; si++) {
          uint8_t sl = pr->samplers[si].slot;
          uint32_t th = (sl < 16u) ? tex_slots[sl] : 0xFFFFFFFFu;
          uint32_t tv = (th < g_wg.s3d_tex_cap && g_wg.s3d_texs[th].alive && pr->samplers[si].dim == 0u)
            ? g_wg.s3d_texs[th].ver : 0u;
          thash = fnv1a_mix_u32(thash, ((uint32_t)sl << 24) ^ tv);
        }
        if (pr->last_tex_bg && pr->last_tex_hash == thash) {
          tex_bg = pr->last_tex_bg;
        } else {
          WG_SAFE_REL(wgpuBindGroupRelease, pr->last_tex_bg);
          WGPUBindGroupEntry ents[32];
          for (uint8_t si = 0u; si < pr->sampler_cnt; si++) {
            uint8_t sl = pr->samplers[si].slot;
            uint32_t th = (sl < 16u) ? tex_slots[sl] : 0xFFFFFFFFu;
            WGPUTextureView tv = (th < g_wg.s3d_tex_cap && g_wg.s3d_texs[th].alive && pr->samplers[si].dim == 0u)
              ? g_wg.s3d_texs[th].view : get_s3d_dummy_view(pr->samplers[si].dim);
            ents[si * 2u] = WGPU_BIND_GROUP_ENTRY_INIT;
            ents[si * 2u].binding = (uint32_t)sl * 2u;
            ents[si * 2u].textureView = tv;
            ents[si * 2u + 1u] = WGPU_BIND_GROUP_ENTRY_INIT;
            ents[si * 2u + 1u].binding = (uint32_t)sl * 2u + 1u;
            ents[si * 2u + 1u].sampler = get_s3d_sampler(pr->samplers[si].wrap, pr->samplers[si].filter, pr->samplers[si].mipmap);
          }
          WGPUBindGroupDescriptor bgd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
          bgd.layout = pr->bgl_tex;
          bgd.entryCount = (size_t)pr->sampler_cnt * 2u;
          bgd.entries = ents;
          pr->last_tex_bg = wgpuDeviceCreateBindGroup(g_wg.device, &bgd);
          pr->last_tex_hash = thash;
          tex_bg = pr->last_tex_bg;
        }
      }

      WGPURenderPassEncoder rp = ensure_active_pass(ec, false);
      wgpuRenderPassEncoderSetScissorRect(rp, (uint32_t)gx0, (uint32_t)gy0, (uint32_t)(gx1 - gx0), (uint32_t)(gy1 - gy0));
      wgpuRenderPassEncoderSetPipeline(rp, pipe);
      uint32_t dyn_offs[2] = { vc_off, fc_off };
      wgpuRenderPassEncoderSetBindGroup(rp, 0u, g_wg.bg_s3d_consts, 2u, dyn_offs);
      if (tex_bg) wgpuRenderPassEncoderSetBindGroup(rp, 1u, tex_bg, 0u, NULL);
      for (uint32_t bi = 0u; bi < vb_cnt; bi++) {
        wgpuRenderPassEncoderSetVertexBuffer(rp, bi, vb_binds[bi], 0u, WGPU_WHOLE_SIZE);
      }
      ib->last_used_frame = g_wg.frame_no;
      wgpuRenderPassEncoderSetIndexBuffer(rp, ib->buf, WGPUIndexFormat_Uint16, 0u, WGPU_WHOLE_SIZE);
      wgpuRenderPassEncoderDrawIndexed(rp, num_tris * 3u, 1u, first_idx, 0, 0u);
    } else {
      break;
    }
  }

  if (ec->pass) {
    wgpuRenderPassEncoderSetScissorRect(ec->pass, 0u, 0u, ec->cw, ec->ch);
  }
}

/* ---- Public Lifecycle & Command Buffer Execution --------------------------- */

bool cf_wgpu_init(const CfWgpuSurfaceDesc *surf, uint32_t width, uint32_t height) {
  if (g_wg.initialized) return true;
  memset(&g_wg, 0, sizeof(g_wg));
  g_wg.w = width > 0u ? width : 800u;
  g_wg.h = height > 0u ? height : 500u;
  snprintf(g_wg.backend_label, sizeof(g_wg.backend_label), "wgpu");

  wgpuSetLogLevel(WGPULogLevel_Error);

  /* Select platform-optimal native backends; on Windows prefer Vulkan first (avoids
   * DX12 64 KB/buffer alignment bloat and 90 ms FXC startup compiles), falling back to DX12. */
  WGPUInstanceBackend backend_order[2] = { WGPUInstanceBackend_All, WGPUInstanceBackend_All };
  int num_backend_tries = 1;
#if defined(_WIN32)
  const char *env_be = getenv("WGPU_BACKEND");
  if (env_be && env_be[0]) {
    if (_stricmp(env_be, "vulkan") == 0 || _stricmp(env_be, "vk") == 0) {
      backend_order[0] = WGPUInstanceBackend_Vulkan;
    } else if (_stricmp(env_be, "dx12") == 0 || _stricmp(env_be, "d3d12") == 0) {
      backend_order[0] = WGPUInstanceBackend_DX12;
    }
  } else {
    backend_order[0] = WGPUInstanceBackend_Vulkan;
    backend_order[1] = WGPUInstanceBackend_DX12;
    num_backend_tries = 2;
  }
#elif defined(__APPLE__)
  backend_order[0] = WGPUInstanceBackend_Metal;
#elif defined(__linux__)
  backend_order[0] = WGPUInstanceBackend_Vulkan | WGPUInstanceBackend_GL;
#endif

  for (int btry = 0; btry < num_backend_tries && !g_wg.adapter; btry++) {
    WG_SAFE_REL(wgpuSurfaceRelease, g_wg.surface);
    WG_SAFE_REL(wgpuInstanceRelease, g_wg.instance);

    WGPUInstanceExtras iextras;
    memset(&iextras, 0, sizeof(iextras));
    iextras.chain.sType = (WGPUSType)WGPUSType_InstanceExtras;
    iextras.backends = backend_order[btry];
    iextras.flags = WGPUInstanceFlag_DiscardHalLabels;
    iextras.dx12ShaderCompiler = WGPUDx12Compiler_Fxc;

    WGPUInstanceDescriptor idesc = WGPU_INSTANCE_DESCRIPTOR_INIT;
    idesc.nextInChain = &iextras.chain;
    g_wg.instance = wgpuCreateInstance(&idesc);
    if (!g_wg.instance) continue;

    if (surf && surf->kind != CF_WGPU_SURFACE_HEADLESS) {
      WGPUSurfaceDescriptor sd = WGPU_SURFACE_DESCRIPTOR_INIT;
#if defined(_WIN32)
      WGPUSurfaceSourceWindowsHWND s_win = WGPU_SURFACE_SOURCE_WINDOWS_HWND_INIT;
      if (surf->kind == CF_WGPU_SURFACE_WIN32 && surf->p1) {
        s_win.hinstance = surf->p0;
        s_win.hwnd = surf->p1;
        sd.nextInChain = &s_win.chain;
        g_wg.surface = wgpuInstanceCreateSurface(g_wg.instance, &sd);
      }
#elif defined(__APPLE__)
      WGPUSurfaceSourceMetalLayer s_mtl = WGPU_SURFACE_SOURCE_METAL_LAYER_INIT;
      if (surf->kind == CF_WGPU_SURFACE_METAL && surf->p0) {
        s_mtl.layer = surf->p0;
        sd.nextInChain = &s_mtl.chain;
        g_wg.surface = wgpuInstanceCreateSurface(g_wg.instance, &sd);
      }
#elif defined(__linux__)
      WGPUSurfaceSourceXlibWindow s_xlib = WGPU_SURFACE_SOURCE_XLIB_WINDOW_INIT;
      if (surf->kind == CF_WGPU_SURFACE_XLIB && surf->p0 && surf->handle) {
        s_xlib.display = surf->p0;
        s_xlib.window = surf->handle;
        sd.nextInChain = &s_xlib.chain;
        g_wg.surface = wgpuInstanceCreateSurface(g_wg.instance, &sd);
      }
#endif
      if (!g_wg.surface) continue;
    }

    /* Request hardware adapter first, then software fallback on last backend try */
    int max_att = (btry + 1 == num_backend_tries) ? 2 : 1;
    for (int attempt = 0; attempt < max_att && !g_wg.adapter; attempt++) {
      WGPURequestAdapterOptions aopts = WGPU_REQUEST_ADAPTER_OPTIONS_INIT;
      aopts.compatibleSurface = g_wg.surface;
      aopts.powerPreference = WGPUPowerPreference_HighPerformance;
      aopts.forceFallbackAdapter = (attempt == 1) ? WGPU_TRUE : WGPU_FALSE;
      WgAdapterReq areq = { NULL, false };
      WGPURequestAdapterCallbackInfo acb = WGPU_REQUEST_ADAPTER_CALLBACK_INFO_INIT;
      acb.mode = WGPUCallbackMode_AllowSpontaneous;
      acb.callback = on_request_adapter;
      acb.userdata1 = &areq;
      wgpuInstanceRequestAdapter(g_wg.instance, &aopts, acb);
      if (areq.adapter) g_wg.adapter = areq.adapter;
    }
  }
  if (!g_wg.adapter) {
    fprintf(stderr, "[CleverFlash wgpu] no compatible GPU/software adapter found\n");
    cf_wgpu_shutdown();
    return false;
  }

  WGPUAdapterInfo ainfo = WGPU_ADAPTER_INFO_INIT;
  if (wgpuAdapterGetInfo(g_wg.adapter, &ainfo) == WGPUStatus_Success) {
    snprintf(g_wg.backend_label, sizeof(g_wg.backend_label), "%s", backend_type_name(ainfo.backendType));
    wgpuAdapterInfoFreeMembers(ainfo);
  }

  /* Cap D3D12 non-sampler descriptor heap (default 1,000,000 wastes RAM on integrated GPUs) */
  WGPUNativeLimits nlimits = WGPU_NATIVE_LIMITS_INIT;
  nlimits.maxNonSamplerBindings = 65536u;
  WGPULimits req_limits = WGPU_LIMITS_INIT;
  req_limits.nextInChain = &nlimits.chain;

  WGPUDeviceDescriptor ddesc = WGPU_DEVICE_DESCRIPTOR_INIT;
  ddesc.label = wg_sv("CleverFlash");
  ddesc.requiredLimits = &req_limits;
  ddesc.uncapturedErrorCallbackInfo.callback = on_uncaptured_error;
  WgDeviceReq dreq = { NULL, false };
  WGPURequestDeviceCallbackInfo dcb = WGPU_REQUEST_DEVICE_CALLBACK_INFO_INIT;
  dcb.mode = WGPUCallbackMode_AllowSpontaneous;
  dcb.callback = on_request_device;
  dcb.userdata1 = &dreq;
  wgpuAdapterRequestDevice(g_wg.adapter, &ddesc, dcb);
  g_wg.device = dreq.device;
  if (!g_wg.device) {
    fprintf(stderr, "[CleverFlash wgpu] failed to create GPU device\n");
    cf_wgpu_shutdown();
    return false;
  }
  g_wg.queue = wgpuDeviceGetQueue(g_wg.device);

  WGPULimits limits = WGPU_LIMITS_INIT;
  g_wg.uni_align = 256u;
  if (wgpuDeviceGetLimits(g_wg.device, &limits) == WGPUStatus_Success && limits.minUniformBufferOffsetAlignment > 256u) {
    g_wg.uni_align = limits.minUniformBufferOffsetAlignment;
  }
  g_wg.solid_stride  = wg_align_up(208u, g_wg.uni_align);
  g_wg.full_stride   = wg_align_up(592u, g_wg.uni_align);
  g_wg.post_stride   = wg_align_up(288u, g_wg.uni_align);
  g_wg.s3d_vc_stride = wg_align_up(4096u, g_wg.uni_align);
  g_wg.s3d_fc_stride = wg_align_up(1024u, g_wg.uni_align);

  /* Surface format selection: always prefer non-sRGB BGRA8Unorm / RGBA8Unorm */
  g_wg.surface_format = WGPUTextureFormat_BGRA8Unorm;
  g_wg.surface_alpha = WGPUCompositeAlphaMode_Opaque;
  g_wg.surface_present = WGPUPresentMode_Fifo;
  if (g_wg.surface) {
    WGPUSurfaceCapabilities caps = WGPU_SURFACE_CAPABILITIES_INIT;
    if (wgpuSurfaceGetCapabilities(g_wg.surface, g_wg.adapter, &caps) == WGPUStatus_Success) {
      if (caps.formatCount > 0u) {
        g_wg.surface_format = caps.formats[0];
        for (size_t i = 0u; i < caps.formatCount; i++) {
          if (caps.formats[i] == WGPUTextureFormat_BGRA8Unorm || caps.formats[i] == WGPUTextureFormat_RGBA8Unorm) {
            g_wg.surface_format = caps.formats[i];
            break;
          }
        }
      }
      if (caps.alphaModeCount > 0u) {
        g_wg.surface_alpha = caps.alphaModes[0];
        for (size_t i = 0u; i < caps.alphaModeCount; i++) {
          if (caps.alphaModes[i] == WGPUCompositeAlphaMode_Opaque) {
            g_wg.surface_alpha = WGPUCompositeAlphaMode_Opaque;
            break;
          }
        }
      }
      wgpuSurfaceCapabilitiesFreeMembers(caps);
    }
    configure_surface(g_wg.w, g_wg.h);
  }

  /* Dynamic uniform ring buffer */
  g_wg.uni_staging = (uint8_t *)calloc(1u, WG_UNI_CAP);
  WGPUBufferDescriptor ubd = WGPU_BUFFER_DESCRIPTOR_INIT;
  ubd.size = WG_UNI_CAP;
  ubd.usage = WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst;
  g_wg.uni_buf = wgpuDeviceCreateBuffer(g_wg.device, &ubd);
  if (!g_wg.uni_staging || !g_wg.uni_buf) { cf_wgpu_shutdown(); return false; }

  /* Core WGSL shader modules */
  g_wg.mod_solid      = create_wgsl_module("cf_2d_solid",      CF_WGSL_2D_SOLID,      strlen(CF_WGSL_2D_SOLID));
  g_wg.mod_cover_full = create_wgsl_module("cf_2d_cover_full", CF_WGSL_2D_COVER_FULL, strlen(CF_WGSL_2D_COVER_FULL));
  g_wg.mod_post1      = create_wgsl_module("cf_post_1tex",     CF_WGSL_POST_1TEX,     strlen(CF_WGSL_POST_1TEX));
  g_wg.mod_post2      = create_wgsl_module("cf_post_2tex",     CF_WGSL_POST_2TEX,     strlen(CF_WGSL_POST_2TEX));
  if (!g_wg.mod_solid || !g_wg.mod_cover_full || !g_wg.mod_post1 || !g_wg.mod_post2) {
    cf_wgpu_shutdown();
    return false;
  }

  /* Bind group layouts */
  {
    WGPUBindGroupLayoutEntry e = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
    e.binding = 0u;
    e.visibility = WGPUShaderStage_Vertex | WGPUShaderStage_Fragment;
    e.buffer.type = WGPUBufferBindingType_Uniform;
    e.buffer.hasDynamicOffset = WGPU_TRUE;
    WGPUBindGroupLayoutDescriptor d = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    d.entryCount = 1u; d.entries = &e;
    g_wg.bgl_dyn_uni = wgpuDeviceCreateBindGroupLayout(g_wg.device, &d);
  }
  {
    WGPUBindGroupLayoutEntry e[2] = { WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT, WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT };
    e[0].binding = 0u; e[0].visibility = WGPUShaderStage_Fragment;
    e[0].texture.sampleType = WGPUTextureSampleType_Float; e[0].texture.viewDimension = WGPUTextureViewDimension_2D;
    e[1].binding = 1u; e[1].visibility = WGPUShaderStage_Fragment;
    e[1].sampler.type = WGPUSamplerBindingType_Filtering;
    WGPUBindGroupLayoutDescriptor d = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    d.entryCount = 2u; d.entries = e;
    g_wg.bgl_tex1 = wgpuDeviceCreateBindGroupLayout(g_wg.device, &d);
  }
  {
    WGPUBindGroupLayoutEntry e[3] = {
      WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT, WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT, WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT
    };
    e[0].binding = 0u; e[0].visibility = WGPUShaderStage_Fragment;
    e[0].texture.sampleType = WGPUTextureSampleType_Float; e[0].texture.viewDimension = WGPUTextureViewDimension_2D;
    e[1].binding = 1u; e[1].visibility = WGPUShaderStage_Fragment;
    e[1].texture.sampleType = WGPUTextureSampleType_Float; e[1].texture.viewDimension = WGPUTextureViewDimension_2D;
    e[2].binding = 2u; e[2].visibility = WGPUShaderStage_Fragment;
    e[2].sampler.type = WGPUSamplerBindingType_Filtering;
    WGPUBindGroupLayoutDescriptor d = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    d.entryCount = 3u; d.entries = e;
    g_wg.bgl_tex2 = wgpuDeviceCreateBindGroupLayout(g_wg.device, &d);
  }
  {
    WGPUBindGroupLayoutEntry e[2] = { WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT, WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT };
    e[0].binding = 0u; e[0].visibility = WGPUShaderStage_Vertex;
    e[0].buffer.type = WGPUBufferBindingType_Uniform; e[0].buffer.hasDynamicOffset = WGPU_TRUE;
    e[1].binding = 1u; e[1].visibility = WGPUShaderStage_Fragment;
    e[1].buffer.type = WGPUBufferBindingType_Uniform; e[1].buffer.hasDynamicOffset = WGPU_TRUE;
    WGPUBindGroupLayoutDescriptor d = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    d.entryCount = 2u; d.entries = e;
    g_wg.bgl_s3d_consts = wgpuDeviceCreateBindGroupLayout(g_wg.device, &d);
  }

  /* Pipeline layouts */
  {
    WGPUPipelineLayoutDescriptor p = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
    p.bindGroupLayoutCount = 1u; p.bindGroupLayouts = &g_wg.bgl_dyn_uni;
    g_wg.pl_solid = wgpuDeviceCreatePipelineLayout(g_wg.device, &p);

    WGPUBindGroupLayout b1[2] = { g_wg.bgl_dyn_uni, g_wg.bgl_tex1 };
    p.bindGroupLayoutCount = 2u; p.bindGroupLayouts = b1;
    g_wg.pl_tex1 = wgpuDeviceCreatePipelineLayout(g_wg.device, &p);

    WGPUBindGroupLayout b2[2] = { g_wg.bgl_dyn_uni, g_wg.bgl_tex2 };
    p.bindGroupLayoutCount = 2u; p.bindGroupLayouts = b2;
    g_wg.pl_tex2 = wgpuDeviceCreatePipelineLayout(g_wg.device, &p);

    p.bindGroupLayoutCount = 1u; p.bindGroupLayouts = &g_wg.bgl_s3d_consts;
    g_wg.pl_s3d_notex = wgpuDeviceCreatePipelineLayout(g_wg.device, &p);
  }

  /* Uniform bind groups */
  {
    WGPUBindGroupEntry e = WGPU_BIND_GROUP_ENTRY_INIT;
    e.binding = 0u; e.buffer = g_wg.uni_buf; e.offset = 0u;
    WGPUBindGroupDescriptor d = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    d.layout = g_wg.bgl_dyn_uni; d.entryCount = 1u; d.entries = &e;

    e.size = 208u; g_wg.bg_solid_uni = wgpuDeviceCreateBindGroup(g_wg.device, &d);
    e.size = 592u; g_wg.bg_full_uni  = wgpuDeviceCreateBindGroup(g_wg.device, &d);
    e.size = 288u; g_wg.bg_post_uni  = wgpuDeviceCreateBindGroup(g_wg.device, &d);

    WGPUBindGroupEntry es[2] = { WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT };
    es[0].binding = 0u; es[0].buffer = g_wg.uni_buf; es[0].offset = 0u; es[0].size = 4096u;
    es[1].binding = 1u; es[1].buffer = g_wg.uni_buf; es[1].offset = 0u; es[1].size = 1024u;
    d.layout = g_wg.bgl_s3d_consts; d.entryCount = 2u; d.entries = es;
    g_wg.bg_s3d_consts = wgpuDeviceCreateBindGroup(g_wg.device, &d);
  }

  /* Shared samplers & 1x1 dummy texture + Stage3D dummy VB */
  {
    WGPUSamplerDescriptor sd = WGPU_SAMPLER_DESCRIPTOR_INIT;
    sd.magFilter = WGPUFilterMode_Linear; sd.minFilter = WGPUFilterMode_Linear;
    sd.addressModeU = WGPUAddressMode_ClampToEdge; sd.addressModeV = WGPUAddressMode_ClampToEdge; sd.addressModeW = WGPUAddressMode_ClampToEdge;
    g_wg.samp_lin_clamp = wgpuDeviceCreateSampler(g_wg.device, &sd);

    sd.addressModeU = WGPUAddressMode_Repeat; sd.addressModeV = WGPUAddressMode_Repeat; sd.addressModeW = WGPUAddressMode_Repeat;
    g_wg.samp_lin_repeat = wgpuDeviceCreateSampler(g_wg.device, &sd);

    sd.magFilter = WGPUFilterMode_Nearest; sd.minFilter = WGPUFilterMode_Nearest;
    sd.addressModeU = WGPUAddressMode_ClampToEdge; sd.addressModeV = WGPUAddressMode_ClampToEdge; sd.addressModeW = WGPUAddressMode_ClampToEdge;
    g_wg.samp_near_clamp = wgpuDeviceCreateSampler(g_wg.device, &sd);

    WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
    td.dimension = WGPUTextureDimension_2D;
    td.size.width = 1u; td.size.height = 1u; td.size.depthOrArrayLayers = 1u;
    td.format = WGPUTextureFormat_RGBA8Unorm;
    td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
    g_wg.dummy_tex = wgpuDeviceCreateTexture(g_wg.device, &td);
    uint8_t zpx[4] = { 0, 0, 0, 0 };
    WGPUTexelCopyTextureInfo dst = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
    dst.texture = g_wg.dummy_tex;
    WGPUTexelCopyBufferLayout ly = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
    ly.bytesPerRow = 4u; ly.rowsPerImage = 1u;
    WGPUExtent3D ext = { 1u, 1u, 1u };
    wgpuQueueWriteTexture(g_wg.queue, &dst, zpx, 4u, &ly, &ext);
    g_wg.dummy_view = wgpuTextureCreateView(g_wg.dummy_tex, NULL);

    WGPUBindGroupEntry e[2] = { WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT };
    e[0].binding = 0u; e[0].textureView = g_wg.dummy_view;
    e[1].binding = 1u; e[1].sampler = g_wg.samp_lin_clamp;
    WGPUBindGroupDescriptor bgd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    bgd.layout = g_wg.bgl_tex1; bgd.entryCount = 2u; bgd.entries = e;
    g_wg.dummy_bg = wgpuDeviceCreateBindGroup(g_wg.device, &bgd);

    float dv[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    g_wg.s3d_dummy_vb = create_vertex_buf(dv, sizeof(dv));
  }

  if (!init_core_pipelines() || !ensure_fbo(g_wg.w, g_wg.h)) {
    cf_wgpu_shutdown();
    return false;
  }

#if defined(_WIN32)
  HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
  g_wg.com_inited = SUCCEEDED(hr);
  CoCreateInstance(&kWgCLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER,
                   &kWgIID_IWICImagingFactory, (void **)&g_wg.wic);
#endif

  g_wg.resource_ver = 1u;
  g_wg.initialized = true;
  return true;
}

bool cf_wgpu_resize(uint32_t width, uint32_t height) {
  if (!g_wg.initialized) return false;
  if (width < 1u) width = 1u;
  if (height < 1u) height = 1u;
  if (width == g_wg.w && height == g_wg.h) return true;
  g_wg.w = width;
  g_wg.h = height;
  if (g_wg.surface) configure_surface(width, height);
  return ensure_fbo(width, height);
}

void cf_wgpu_clear_resources(void) {
  if (!g_wg.initialized) return;
  for (uint32_t i = 0u; i < WG_MAX_RES; i++) {
    if (g_wg.shapes[i].used) free_shape((uint16_t)i);
    if (g_wg.textures[i].used) free_tex((uint16_t)i);
  }
  destroy_filter_cache();
  memset(g_wg.fcache_seen_hash, 0, sizeof(g_wg.fcache_seen_hash));
  memset(g_wg.fcache_seen_len, 0, sizeof(g_wg.fcache_seen_len));
  clear_stage3d_resources();
  flush_deferred_releases();
  wgpuDevicePoll(g_wg.device, WGPU_TRUE, NULL);
}

const char *cf_wgpu_backend_label(void) {
  return g_wg.backend_label[0] ? g_wg.backend_label : "wgpu";
}

bool cf_wgpu_execute_cmdbuf(const uint8_t *cmd, size_t cmd_len, bool present) {
  if (!g_wg.initialized || !cmd || cmd_len < 24u) return false;
  WgRd r = { cmd, cmd_len, 0u };
  if (wg_u32(&r) != 0x52474643u) return false; /* "CFGR" */
  uint16_t ver = wg_u16(&r);
  if (ver != 1u && ver != 2u && ver != 3u) return false;
  (void)wg_u16(&r); /* reserved */

  float min_x = wg_f32(&r), min_y = wg_f32(&r);
  float stage_w = wg_f32(&r); if (stage_w < 1.0f) stage_w = 1.0f;
  float stage_h = wg_f32(&r); if (stage_h < 1.0f) stage_h = 1.0f;

  if (!ensure_fbo(g_wg.w, g_wg.h)) return false;
  g_wg.frame_no++;
  g_wg.uni_offset = 0u;

  float sx = (float)g_wg.w / stage_w;
  float sy = (float)g_wg.h / stage_h;
  float sc = (sx < sy) ? sx : sy;
  int32_t vp_w = (int32_t)lroundf(stage_w * sc); if (vp_w < 1) vp_w = 1;
  int32_t vp_h = (int32_t)lroundf(stage_h * sc); if (vp_h < 1) vp_h = 1;
  int32_t vp_x = ((int32_t)g_wg.w - vp_w) / 2;
  int32_t vp_y = ((int32_t)g_wg.h - vp_h) / 2;

  WgExecCtx ec;
  memset(&ec, 0, sizeof(ec));
  ec.enc = wgpuDeviceCreateCommandEncoder(g_wg.device, NULL);
  ec.cw = g_wg.w; ec.ch = g_wg.h;
  ec.vp_x = vp_x; ec.vp_y = vp_y; ec.vp_w = vp_w; ec.vp_h = vp_h;
  ec.min_x = min_x; ec.min_y = min_y; ec.stage_w = stage_w; ec.stage_h = stage_h;
  ec.inv_w = 1.0f / stage_w; ec.inv_h = 1.0f / stage_h; ec.sc = sc;
  ec.main_clear_color.r = 0.04; ec.main_clear_color.g = 0.05; ec.main_clear_color.b = 0.09; ec.main_clear_color.a = 1.0;
  ec.cur_target_kind = -1;

  int filter_overflow = 0;
  bool direct_cm_active = false;
  float direct_cm_mat[20];
  size_t direct_cm_end = 0u;

  while (r.pos < r.len) {
    if (direct_cm_active && r.pos == direct_cm_end) {
      uint8_t fop = wg_u8(&r);
      if (fop == 11u) {
        uint8_t fcnt = wg_u8(&r);
        for (uint8_t fi = 0u; fi < fcnt; fi++) {
          uint8_t kind = wg_u8(&r);
          r.pos += 26u;
          if (kind == 4u) r.pos += 80u;
          else if (kind == 5u) { uint8_t mx = wg_u8(&r), my = wg_u8(&r); r.pos += 8u + (size_t)mx * (size_t)my * 4u; }
          else if (kind == 6u) r.pos += 21u;
          else if (kind == 7u || kind == 8u) { uint8_t scnt = wg_u8(&r); r.pos += (size_t)scnt * 5u; }
        }
      }
      direct_cm_active = false;
      continue;
    }

    uint8_t op = wg_u8(&r);
    if (op == 0xFFu) break;

    if (op == 1u) { /* CMD_CLEAR */
      float cr = (float)wg_u8(&r) / 255.0f;
      float cg = (float)wg_u8(&r) / 255.0f;
      float cb = (float)wg_u8(&r) / 255.0f;
      float ca = (float)wg_u8(&r) / 255.0f;
      if (ec.cur_target_kind < 0 && !ec.main_inited) {
        ec.main_clear_color.r = cr; ec.main_clear_color.g = cg; ec.main_clear_color.b = cb; ec.main_clear_color.a = ca;
        ensure_active_pass(&ec, false);
      } else {
        uint32_t off = alloc_uni(&ec, g_wg.solid_stride);
        float z4[4] = { 0, 0, 0, 0 }, o4[4] = { 1, 1, 1, 1 }, c4[4] = { cr, cg, cb, ca };
        write_solid_uni(off, 1, 0, 0, 1, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0, o4, z4, c4, NULL, 0u);
        WGPURenderPassEncoder rp = ensure_active_pass(&ec, false);
        wgpuRenderPassEncoderSetPipeline(rp, g_wg.pipe_clear_color);
        wgpuRenderPassEncoderSetBindGroup(rp, 0u, g_wg.bg_solid_uni, 1u, &off);
        wgpuRenderPassEncoderDraw(rp, 3u, 1u, 0u, 0u);
      }
    } else if (op == 2u) { /* CMD_UPLOAD_TEX_RGBA */
      uint16_t tid = wg_u16(&r), tw = wg_u16(&r), th = wg_u16(&r);
      uint32_t blen = wg_u32(&r);
      if (wg_has(&r, blen)) {
        if (blen >= (uint32_t)tw * (uint32_t)th * 4u) upload_tex_rgba(tid, tw, th, r.p + r.pos);
        r.pos += blen;
      } else { r.pos = r.len; }
    } else if (op == 3u) { /* CMD_UPLOAD_TEX_JPEG */
      uint16_t tid = wg_u16(&r); (void)wg_u16(&r); (void)wg_u16(&r);
      uint32_t jlen = wg_u32(&r), alen = wg_u32(&r);
      if (wg_has(&r, (size_t)jlen + alen)) {
        upload_tex_jpeg(tid, r.p + r.pos, jlen, alen ? (r.p + r.pos + jlen) : NULL, alen);
        r.pos += (size_t)jlen + alen;
      } else { r.pos = r.len; }
    } else if (op == 4u) {
      free_tex(wg_u16(&r));
    } else if (op == 5u) {
      upload_shape(&r);
    } else if (op == 6u) {
      free_shape(wg_u16(&r));
    } else if (op == 7u) { /* CMD_DRAW_SHAPE */
      uint16_t cid = wg_u16(&r);
      uint8_t clip_lvl = wg_u8(&r);
      uint8_t flags = wg_u8(&r);
      bool is_mask = (flags & 1u) != 0u;
      float ma = wg_f32(&r), mb = wg_f32(&r), mc = wg_f32(&r), md = wg_f32(&r), mtx = wg_f32(&r), mty = wg_f32(&r);
      float cxm[4] = { wg_f32(&r), wg_f32(&r), wg_f32(&r), wg_f32(&r) };
      float cxa[4] = { wg_f32(&r), wg_f32(&r), wg_f32(&r), wg_f32(&r) };

      const WgShape *sh = &g_wg.shapes[cid];
      if (!sh->used) continue;

      uint8_t draw_blend = ec.active_blend;
      if (ec.fdepth > 0) {
        WgFilterFrame *top = &ec.fstack[ec.fdepth - 1];
        if (!top->stencil_init && clip_lvl > 0u) {
          top->stencil_init = true;
          top->parent_clip_lvl = clip_lvl;
          top->init_stencil_val = (uint8_t)(clip_lvl << 1);
          if (top->pass_inited) {
            end_active_pass(&ec);
            top->pass_inited = false;
          }
        } else {
          top->stencil_init = true;
        }
        if (top->blend_changed_after_draw) {
          top->composite_blend = top->saved_parent_blend;
          top->captured_leading = false;
        }
        draw_blend = top->inner_blend;
        if (!is_mask) {
          top->drawn_yet = true;
          if (sh->min_x <= sh->max_x && sh->min_y <= sh->max_y) {
            float xs[4] = {
              ma * sh->min_x + mc * sh->min_y + mtx, ma * sh->max_x + mc * sh->min_y + mtx,
              ma * sh->max_x + mc * sh->max_y + mtx, ma * sh->min_x + mc * sh->max_y + mtx
            };
            float ys[4] = {
              mb * sh->min_x + md * sh->min_y + mty, mb * sh->max_x + md * sh->min_y + mty,
              mb * sh->max_x + md * sh->max_y + mty, mb * sh->min_x + md * sh->max_y + mty
            };
            float lo_x = xs[0], hi_x = xs[0], lo_y = ys[0], hi_y = ys[0];
            for (int k = 1; k < 4; k++) {
              if (xs[k] < lo_x) lo_x = xs[k]; if (xs[k] > hi_x) hi_x = xs[k];
              if (ys[k] < lo_y) lo_y = ys[k]; if (ys[k] > hi_y) hi_y = ys[k];
            }
            float pmin_x = (float)ec.vp_x + (lo_x - ec.min_x) * ec.sc;
            float pmax_x = (float)ec.vp_x + (hi_x - ec.min_x) * ec.sc;
            float pmin_y = (float)ec.vp_y + (lo_y - ec.min_y) * ec.sc;
            float pmax_y = (float)ec.vp_y + (hi_y - ec.min_y) * ec.sc;
            if (pmin_x < top->min_x) top->min_x = pmin_x;
            if (pmax_x > top->max_x) top->max_x = pmax_x;
            if (pmin_y < top->min_y) top->min_y = pmin_y;
            if (pmax_y > top->max_y) top->max_y = pmax_y;
          }
        }
      }

      uint32_t ref1 = (uint32_t)clip_lvl << 1;
      uint32_t ref2 = ref1 | 1u;
      const float *cm_ptr = direct_cm_active ? direct_cm_mat : NULL;

      if (!sh->vb) continue;
      for (uint16_t li = 0u; li < sh->layer_cnt; li++) {
        const WgLayer *ly = &sh->layers[li];
        for (uint16_t fi = 0u; fi < ly->fill_cnt; fi++) {
          const WgFillBatch *fb = &ly->fills[fi];
          if (fb->tri_cnt == 0u || fb->vb_size == 0u) continue;

          if (is_mask || fb->fill_kind == 0u) {
            uint32_t off = alloc_uni(&ec, g_wg.solid_stride);
            write_solid_uni(off, ma, mb, mc, md, mtx, mty, min_x, min_y, ec.inv_w, ec.inv_h,
                            fb->bbox[0], fb->bbox[1], fb->bbox[2], fb->bbox[3],
                            cxm, cxa, fb->solid, cm_ptr, draw_blend);
            WGPURenderPassEncoder rp = ensure_active_pass(&ec, false);
            wgpuRenderPassEncoderSetPipeline(rp, g_wg.pipe_stencil);
            wgpuRenderPassEncoderSetStencilReference(rp, ref1);
            wgpuRenderPassEncoderSetBindGroup(rp, 0u, g_wg.bg_solid_uni, 1u, &off);
            wgpuRenderPassEncoderSetVertexBuffer(rp, 0u, sh->vb, fb->vb_off, fb->vb_size);
            wgpuRenderPassEncoderDraw(rp, fb->tri_cnt * 3u, 1u, 0u, 0u);

            wgpuRenderPassEncoderSetPipeline(rp, is_mask ? g_wg.pipe_mask_push : get_draw_pipeline(0u, draw_blend, false));
            wgpuRenderPassEncoderSetStencilReference(rp, ref2);
            wgpuRenderPassEncoderSetBindGroup(rp, 0u, g_wg.bg_solid_uni, 1u, &off);
            wgpuRenderPassEncoderDraw(rp, 6u, 1u, 0u, 0u);
          } else {
            const WgTex *gt = (fb->fill_kind == 4u) ? &g_wg.textures[fb->bmp_id] : NULL;
            if (gt && !gt->used) gt = NULL;
            uint32_t off = alloc_uni(&ec, g_wg.full_stride);
            write_full_cover_uni(off, ma, mb, mc, md, mtx, mty, min_x, min_y, ec.inv_w, ec.inv_h,
                                 fb, cxm, cxa, cm_ptr, draw_blend, gt);
            WGPURenderPassEncoder rp = ensure_active_pass(&ec, false);
            wgpuRenderPassEncoderSetPipeline(rp, g_wg.pipe_stencil);
            wgpuRenderPassEncoderSetStencilReference(rp, ref1);
            wgpuRenderPassEncoderSetBindGroup(rp, 0u, g_wg.bg_solid_uni, 1u, &off);
            wgpuRenderPassEncoderSetVertexBuffer(rp, 0u, sh->vb, fb->vb_off, fb->vb_size);
            wgpuRenderPassEncoderDraw(rp, fb->tri_cnt * 3u, 1u, 0u, 0u);

            wgpuRenderPassEncoderSetPipeline(rp, get_draw_pipeline(1u, draw_blend, false));
            wgpuRenderPassEncoderSetStencilReference(rp, ref2);
            wgpuRenderPassEncoderSetBindGroup(rp, 0u, g_wg.bg_full_uni, 1u, &off);
            WGPUBindGroup tbg = gt ? (fb->bmp_clip ? gt->bg_clamp : gt->bg_repeat) : g_wg.dummy_bg;
            wgpuRenderPassEncoderSetBindGroup(rp, 1u, tbg, 0u, NULL);
            wgpuRenderPassEncoderDraw(rp, 6u, 1u, 0u, 0u);
          }
        }

        if (!is_mask) {
          for (uint16_t si = 0u; si < ly->stroke_cnt; si++) {
            const WgStrokeBatch *sb = &ly->strokes[si];
            if (sb->tri_cnt == 0u || sb->vb_size == 0u) continue;
            uint32_t off = alloc_uni(&ec, g_wg.solid_stride);
            write_solid_uni(off, ma, mb, mc, md, mtx, mty, min_x, min_y, ec.inv_w, ec.inv_h,
                            0, 0, 0, 0, cxm, cxa, sb->col, cm_ptr, draw_blend);
            WGPURenderPassEncoder rp = ensure_active_pass(&ec, false);
            wgpuRenderPassEncoderSetPipeline(rp, get_draw_pipeline(2u, draw_blend, false));
            wgpuRenderPassEncoderSetStencilReference(rp, ref1);
            wgpuRenderPassEncoderSetBindGroup(rp, 0u, g_wg.bg_solid_uni, 1u, &off);
            wgpuRenderPassEncoderSetVertexBuffer(rp, 0u, sh->vb, sb->vb_off, sb->vb_size);
            wgpuRenderPassEncoderDraw(rp, sb->tri_cnt * 3u, 1u, 0u, 0u);
          }
        }
      }
    } else if (op == 8u) { /* CMD_CLIP_POP */
      uint8_t target_lvl = wg_u8(&r);
      uint32_t off = alloc_uni(&ec, g_wg.solid_stride);
      WGPURenderPassEncoder rp = ensure_active_pass(&ec, false);
      wgpuRenderPassEncoderSetPipeline(rp, g_wg.pipe_clip_pop);
      wgpuRenderPassEncoderSetStencilReference(rp, (uint32_t)target_lvl << 1);
      wgpuRenderPassEncoderSetBindGroup(rp, 0u, g_wg.bg_solid_uni, 1u, &off);
      wgpuRenderPassEncoderDraw(rp, 3u, 1u, 0u, 0u);
    } else if (op == 9u) { /* CMD_SET_BLEND */
      uint8_t bm = wg_u8(&r);
      ec.active_blend = bm;
      if (ec.fdepth > 0) {
        WgFilterFrame *top = &ec.fstack[ec.fdepth - 1];
        if (!top->drawn_yet && !top->captured_leading) {
          top->composite_blend = bm;
          top->captured_leading = true;
        } else {
          top->inner_blend = bm;
          if (top->drawn_yet) top->blend_changed_after_draw = true;
        }
      }
    } else if (op == 10u) { /* CMD_FILTER_BEGIN */
      (void)wg_u8(&r); /* filterCount hint */
      if (filter_overflow > 0) {
        filter_overflow++;
      } else {
        WgFilterScan scan = scan_filter_group(cmd, cmd_len, r.pos, ec.active_blend, ec.fdepth > 0, &ec);
        if (scan.valid && scan.offscreen) {
          r.pos = scan.end_after_filter_end;
          ec.active_blend = scan.last_blend;
        } else if (scan.valid && scan.can_direct_cm) {
          memcpy(direct_cm_mat, scan.outer_single_cm, sizeof(direct_cm_mat));
          direct_cm_end = scan.end_filter_start;
          direct_cm_active = true;
        } else if (scan.valid && scan.has_cache_key && ec.fdepth == 0) {
          WgFilterCacheEntry *hit = find_filter_cache(scan.cache_hash, scan.cache_stream_len);
          if (hit) {
            draw_cached_filter(&ec, hit);
            r.pos = scan.end_after_filter_end;
            ec.active_blend = scan.last_blend;
            continue;
          }
          goto push_filter_slot;
        } else {
        push_filter_slot:
          if (ec.fdepth < (int)WG_MAX_FILTER_DEPTH && ensure_filter_pool(ec.cw, ec.ch, ec.fdepth)) {
            end_active_pass(&ec);
            uint8_t parent_eff_blend = ec.active_blend;
            if (ec.fdepth > 0) {
              WgFilterFrame *ptop = &ec.fstack[ec.fdepth - 1];
              if (ptop->blend_changed_after_draw) {
                ptop->composite_blend = ptop->saved_parent_blend;
                ptop->captured_leading = false;
              }
              parent_eff_blend = ptop->inner_blend;
              ptop->drawn_yet = true;
            }
            WgFilterFrame *fr = &ec.fstack[ec.fdepth];
            memset(fr, 0, sizeof(*fr));
            fr->slot = ec.fdepth;
            fr->prev_target_kind = ec.cur_target_kind;
            fr->saved_parent_blend = parent_eff_blend;
            fr->composite_blend = parent_eff_blend;
            fr->inner_blend = 0u;
            fr->parent_clip_lvl = 0u;
            fr->init_stencil_val = 0u;
            fr->stencil_init = false;
            fr->min_x = 1e30f; fr->min_y = 1e30f;
            fr->max_x = -1e30f; fr->max_y = -1e30f;
            if (scan.valid && scan.has_cache_key) {
              fr->has_cache_key = true;
              fr->cache_hash = scan.cache_hash;
              fr->cache_stream_len = scan.cache_stream_len;
            }
            ec.cur_target_kind = fr->slot;
            ec.fdepth++;
          } else {
            filter_overflow++;
          }
        }
      }
    } else if (op == 11u) { /* CMD_FILTER_END */
      uint8_t fcnt = wg_u8(&r);
      WgFilterSpec specs[WG_MAX_FILTERS_PER_GROUP];
      uint32_t kept = 0u;
      for (uint8_t fi = 0u; fi < fcnt; fi++) {
        WgFilterSpec sp;
        memset(&sp, 0, sizeof(sp));
        sp.kind = wg_u8(&r);
        sp.r = wg_u8(&r); sp.g = wg_u8(&r); sp.b = wg_u8(&r); sp.a = wg_u8(&r);
        sp.blur_x = wg_f32(&r); sp.blur_y = wg_f32(&r);
        sp.strength = wg_f32(&r); sp.distance = wg_f32(&r); sp.angle_rad = wg_f32(&r);
        sp.passes = wg_u8(&r); sp.flags = wg_u8(&r);
        if (sp.kind == 4u) {
          for (int mi = 0; mi < 20; mi++) sp.matrix[mi] = wg_f32(&r);
        } else if (sp.kind == 5u) {
          sp.conv_x = wg_u8(&r); sp.conv_y = wg_u8(&r);
          sp.conv_div = wg_f32(&r); sp.conv_bias = wg_f32(&r);
          int kn = (int)sp.conv_x * (int)sp.conv_y;
          for (int ki = 0; ki < kn; ki++) {
            float kv = wg_f32(&r);
            if (ki < 25) sp.conv_k[ki] = kv;
          }
        } else if (sp.kind == 6u) {
          sp.disp_tex_id = wg_u16(&r);
          sp.disp_cx = wg_u8(&r); sp.disp_cy = wg_u8(&r);
          sp.disp_sx = wg_f32(&r); sp.disp_sy = wg_f32(&r);
          sp.disp_mode = wg_u8(&r);
          sp.disp_mx = wg_f32(&r); sp.disp_my = wg_f32(&r);
        } else if (sp.kind == 7u || sp.kind == 8u) {
          uint8_t scnt = wg_u8(&r);
          sp.grad_cnt = (scnt > 8u) ? 8u : scnt;
          for (uint8_t si = 0u; si < scnt; si++) {
            uint8_t rat = wg_u8(&r), gr = wg_u8(&r), gg = wg_u8(&r), gb = wg_u8(&r), ga = wg_u8(&r);
            if (si < 8u) {
              sp.grad_ratios[si] = (float)rat / 255.0f;
              sp.grad_colors[si * 4u + 0u] = (float)gr / 255.0f;
              sp.grad_colors[si * 4u + 1u] = (float)gg / 255.0f;
              sp.grad_colors[si * 4u + 2u] = (float)gb / 255.0f;
              sp.grad_colors[si * 4u + 3u] = (float)ga / 255.0f;
            }
          }
        }
        if (kept < WG_MAX_FILTERS_PER_GROUP) specs[kept++] = sp;
      }

      if (filter_overflow > 0) {
        filter_overflow--;
      } else if (ec.fdepth > 0) {
        ec.fdepth--;
        WgFilterFrame fr = ec.fstack[ec.fdepth];
        if (fr.blend_changed_after_draw) fr.composite_blend = fr.saved_parent_blend;
        WgRect out_r;
        if (apply_filter_chain_and_composite(&ec, &fr, specs, kept, &out_r) && ec.fdepth > 0) {
          WgFilterFrame *ptop = &ec.fstack[ec.fdepth - 1];
          ptop->drawn_yet = true;
          if ((float)out_r.x < ptop->min_x) ptop->min_x = (float)out_r.x;
          if ((float)out_r.y < ptop->min_y) ptop->min_y = (float)out_r.y;
          if ((float)(out_r.x + out_r.w) > ptop->max_x) ptop->max_x = (float)(out_r.x + out_r.w);
          if ((float)(out_r.y + out_r.h) > ptop->max_y) ptop->max_y = (float)(out_r.y + out_r.h);
        }
        ec.active_blend = fr.saved_parent_blend;
      }
    } else if (op == 12u) { /* CMD_STAGE3D_STREAM */
      uint32_t blen = wg_u32(&r);
      if (wg_has(&r, blen)) {
        execute_stage3d_stream(&ec, r.p + r.pos, blen);
        r.pos += blen;
      } else { r.pos = r.len; }
    } else {
      break;
    }
  }

  if (!ec.main_inited) ensure_active_pass(&ec, true);
  end_active_pass(&ec);

  /* Resolve main 4x MSAA -> msaa_resolve_tex */
  {
    WGPURenderPassColorAttachment ca = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
    ca.view = g_wg.msaa_color_view;
    ca.resolveTarget = g_wg.msaa_resolve_view;
    ca.loadOp = WGPULoadOp_Load;
    ca.storeOp = WGPUStoreOp_Discard;
    WGPURenderPassDescriptor rpd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
    rpd.colorAttachmentCount = 1u;
    rpd.colorAttachments = &ca;
    WGPURenderPassEncoder rp = wgpuCommandEncoderBeginRenderPass(ec.enc, &rpd);
    wgpuRenderPassEncoderEnd(rp);
    wgpuRenderPassEncoderRelease(rp);
  }

  /* Present to OS surface when windowed */
  WGPUSurfaceTexture st = WGPU_SURFACE_TEXTURE_INIT;
  bool did_acquire = false;
  if (present && g_wg.surface && g_wg.surface_configured) {
    wgpuSurfaceGetCurrentTexture(g_wg.surface, &st);
    if (st.status == WGPUSurfaceGetCurrentTextureStatus_Outdated ||
        st.status == WGPUSurfaceGetCurrentTextureStatus_Lost) {
      if (st.texture) wgpuTextureRelease(st.texture);
      st = WGPU_SURFACE_TEXTURE_INIT;
      configure_surface(g_wg.w, g_wg.h);
      wgpuSurfaceGetCurrentTexture(g_wg.surface, &st);
    }
    if ((st.status == WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal ||
         st.status == WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal) && st.texture) {
      did_acquire = true;
      uint32_t pres_off = alloc_uni(&ec, g_wg.post_stride);
      WGPUTextureView sw_view = wgpuTextureCreateView(st.texture, NULL);
      WGPURenderPassColorAttachment ca = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
      ca.view = sw_view;
      ca.clearValue.r = 0.04; ca.clearValue.g = 0.05; ca.clearValue.b = 0.09; ca.clearValue.a = 1.0;
      ca.loadOp = WGPULoadOp_Clear;
      ca.storeOp = WGPUStoreOp_Store;
      WGPURenderPassDescriptor rpd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
      rpd.colorAttachmentCount = 1u;
      rpd.colorAttachments = &ca;
      WGPURenderPassEncoder rp = wgpuCommandEncoderBeginRenderPass(ec.enc, &rpd);
      wgpuRenderPassEncoderSetViewport(rp, 0.0f, 0.0f, (float)g_wg.w, (float)g_wg.h, 0.0f, 1.0f);
      wgpuRenderPassEncoderSetPipeline(rp, g_wg.pipe_present);
      wgpuRenderPassEncoderSetBindGroup(rp, 0u, g_wg.bg_post_uni, 1u, &pres_off);
      wgpuRenderPassEncoderSetBindGroup(rp, 1u, g_wg.msaa_resolve_bg, 0u, NULL);
      wgpuRenderPassEncoderDraw(rp, 3u, 1u, 0u, 0u);
      wgpuRenderPassEncoderEnd(rp);
      wgpuRenderPassEncoderRelease(rp);
      wgpuTextureViewRelease(sw_view);
    } else if (st.texture) {
      wgpuTextureRelease(st.texture);
      st.texture = NULL;
    }
  }

  if (g_wg.has_last_sub) {
    wgpuDevicePoll(g_wg.device, WGPU_TRUE, &g_wg.last_sub_idx);
    g_wg.has_last_sub = false;
  }
  if (g_wg.uni_offset > 0u) {
    wgpuQueueWriteBuffer(g_wg.queue, g_wg.uni_buf, 0u, g_wg.uni_staging, g_wg.uni_offset);
  }
  WGPUCommandBuffer cb = wgpuCommandEncoderFinish(ec.enc, NULL);
  wgpuCommandEncoderRelease(ec.enc);
  g_wg.last_sub_idx = wgpuQueueSubmitForIndex(g_wg.queue, 1u, &cb);
  g_wg.has_last_sub = true;
  wgpuCommandBufferRelease(cb);

  if (did_acquire) {
    wgpuSurfacePresent(g_wg.surface);
    wgpuTextureRelease(st.texture);
  }

  flush_deferred_releases();

  /* Expire stale filter cache entries periodically */
  if ((g_wg.frame_no & 31u) == 0u && g_wg.fcache_bytes > 0u) {
    for (uint32_t i = 0u; i < WG_FILTER_CACHE_SLOTS; i++) {
      WgFilterCacheEntry *e = &g_wg.fcache[i];
      if (e->used && g_wg.frame_no - e->last_frame > WG_FILTER_CACHE_TTL_FRAMES) {
        WG_SAFE_REL(wgpuBindGroupRelease, e->bg);
        if (e->tex) { wgpuTextureDestroy(e->tex); wgpuTextureRelease(e->tex); }
        g_wg.fcache_bytes -= e->bytes;
        memset(e, 0, sizeof(*e));
      }
    }
  }

  /* Drive wgpu-core lifetime tracker so completed staging buffers & destroyed resources are reclaimed! */
  wgpuDevicePoll(g_wg.device, WGPU_FALSE, NULL);
  return true;
}

bool cf_wgpu_save_bmp(const char *path) {
  if (!g_wg.initialized || !g_wg.msaa_resolve_tex || !path) return false;
  uint32_t w = g_wg.fbo_w, h = g_wg.fbo_h;
  if (w == 0u || h == 0u) return false;

  uint32_t bpr = wg_align_up(w * 4u, 256u);
  uint64_t buf_sz = (uint64_t)bpr * (uint64_t)h;
  WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
  bd.size = buf_sz;
  bd.usage = WGPUBufferUsage_CopyDst | WGPUBufferUsage_MapRead;
  WGPUBuffer stg = wgpuDeviceCreateBuffer(g_wg.device, &bd);
  if (!stg) return false;

  WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_wg.device, NULL);
  WGPUTexelCopyTextureInfo src = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
  src.texture = g_wg.msaa_resolve_tex;
  WGPUTexelCopyBufferInfo dst = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
  dst.buffer = stg;
  dst.layout.bytesPerRow = bpr;
  dst.layout.rowsPerImage = h;
  WGPUExtent3D ext = { w, h, 1u };
  wgpuCommandEncoderCopyTextureToBuffer(enc, &src, &dst, &ext);
  WGPUCommandBuffer cb = wgpuCommandEncoderFinish(enc, NULL);
  wgpuCommandEncoderRelease(enc);
  wgpuQueueSubmit(g_wg.queue, 1u, &cb);
  wgpuCommandBufferRelease(cb);

  WgMapReq mreq = { WGPUMapAsyncStatus_Error, false };
  WGPUBufferMapCallbackInfo mcb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
  mcb.mode = WGPUCallbackMode_AllowSpontaneous;
  mcb.callback = on_buffer_map;
  mcb.userdata1 = &mreq;
  wgpuBufferMapAsync(stg, WGPUMapMode_Read, 0u, (size_t)buf_sz, mcb);
  while (!mreq.done) {
    wgpuDevicePoll(g_wg.device, WGPU_TRUE, NULL);
  }
  if (mreq.status != WGPUMapAsyncStatus_Success) {
    wgpuBufferRelease(stg);
    return false;
  }

  const uint8_t *mapped = (const uint8_t *)wgpuBufferGetConstMappedRange(stg, 0u, (size_t)buf_sz);
  bool ok = false;
  if (mapped) {
    FILE *fp = fopen(path, "wb");
    if (fp) {
      uint32_t row_bytes = (w * 3u + 3u) & ~3u;
      uint32_t img_bytes = row_bytes * h;
      uint32_t file_bytes = 54u + img_bytes;
      uint8_t hdr[54];
      memset(hdr, 0, sizeof(hdr));
      hdr[0] = 'B'; hdr[1] = 'M';
      hdr[2] = (uint8_t)(file_bytes & 0xFFu); hdr[3] = (uint8_t)((file_bytes >> 8) & 0xFFu);
      hdr[4] = (uint8_t)((file_bytes >> 16) & 0xFFu); hdr[5] = (uint8_t)((file_bytes >> 24) & 0xFFu);
      hdr[10] = 54u; hdr[14] = 40u;
      hdr[18] = (uint8_t)(w & 0xFFu); hdr[19] = (uint8_t)((w >> 8) & 0xFFu);
      hdr[20] = (uint8_t)((w >> 16) & 0xFFu); hdr[21] = (uint8_t)((w >> 24) & 0xFFu);
      hdr[22] = (uint8_t)(h & 0xFFu); hdr[23] = (uint8_t)((h >> 8) & 0xFFu);
      hdr[24] = (uint8_t)((h >> 16) & 0xFFu); hdr[25] = (uint8_t)((h >> 24) & 0xFFu);
      hdr[26] = 1u; hdr[28] = 24u;
      hdr[34] = (uint8_t)(img_bytes & 0xFFu); hdr[35] = (uint8_t)((img_bytes >> 8) & 0xFFu);
      hdr[36] = (uint8_t)((img_bytes >> 16) & 0xFFu); hdr[37] = (uint8_t)((img_bytes >> 24) & 0xFFu);
      fwrite(hdr, 1u, 54u, fp);

      uint8_t *row = (uint8_t *)calloc(1u, row_bytes);
      if (row) {
        for (int32_t y = (int32_t)h - 1; y >= 0; y--) {
          const uint8_t *src_row = mapped + (size_t)y * bpr;
          for (uint32_t x = 0u; x < w; x++) {
            row[x * 3u + 0u] = src_row[x * 4u + 2u];
            row[x * 3u + 1u] = src_row[x * 4u + 1u];
            row[x * 3u + 2u] = src_row[x * 4u + 0u];
          }
          fwrite(row, 1u, row_bytes, fp);
        }
        free(row);
        ok = true;
      }
      fclose(fp);
    }
  }
  wgpuBufferUnmap(stg);
  wgpuBufferDestroy(stg);
  wgpuBufferRelease(stg);
  return ok;
}

void cf_wgpu_shutdown(void) {
  if (g_wg.device) {
    cf_wgpu_clear_resources();
  }
  destroy_filter_pool();

  WG_SAFE_REL(wgpuBindGroupRelease, g_wg.msaa_resolve_bg);
  WG_SAFE_REL(wgpuTextureViewRelease, g_wg.msaa_color_view);
  if (g_wg.msaa_color_tex) { wgpuTextureDestroy(g_wg.msaa_color_tex); wgpuTextureRelease(g_wg.msaa_color_tex); g_wg.msaa_color_tex = NULL; }
  WG_SAFE_REL(wgpuTextureViewRelease, g_wg.msaa_resolve_view);
  if (g_wg.msaa_resolve_tex) { wgpuTextureDestroy(g_wg.msaa_resolve_tex); wgpuTextureRelease(g_wg.msaa_resolve_tex); g_wg.msaa_resolve_tex = NULL; }
  WG_SAFE_REL(wgpuTextureViewRelease, g_wg.msaa_ds_view);
  if (g_wg.msaa_ds_tex) { wgpuTextureDestroy(g_wg.msaa_ds_tex); wgpuTextureRelease(g_wg.msaa_ds_tex); g_wg.msaa_ds_tex = NULL; }

  for (uint32_t k = 0u; k < 5u; k++) {
    for (uint32_t b = 0u; b < 15u; b++) {
      for (uint32_t c = 0u; c < 2u; c++) {
        WG_SAFE_REL(wgpuRenderPipelineRelease, g_wg.draw_pipes[k][b][c]);
      }
    }
  }
  WG_SAFE_REL(wgpuRenderPipelineRelease, g_wg.pipe_stencil);
  WG_SAFE_REL(wgpuRenderPipelineRelease, g_wg.pipe_mask_push);
  WG_SAFE_REL(wgpuRenderPipelineRelease, g_wg.pipe_clip_pop);
  WG_SAFE_REL(wgpuRenderPipelineRelease, g_wg.pipe_clear_color);
  WG_SAFE_REL(wgpuRenderPipelineRelease, g_wg.pipe_blur);
  WG_SAFE_REL(wgpuRenderPipelineRelease, g_wg.pipe_color_matrix);
  WG_SAFE_REL(wgpuRenderPipelineRelease, g_wg.pipe_convolution);
  WG_SAFE_REL(wgpuRenderPipelineRelease, g_wg.pipe_glow_shadow);
  WG_SAFE_REL(wgpuRenderPipelineRelease, g_wg.pipe_displacement);
  WG_SAFE_REL(wgpuRenderPipelineRelease, g_wg.pipe_gradient_filter);
  WG_SAFE_REL(wgpuRenderPipelineRelease, g_wg.pipe_present);

  for (uint32_t i = 0u; i < WG_S3D_MAX_SAMPLERS; i++) {
    if (g_wg.s3d_samplers[i].used) {
      WG_SAFE_REL(wgpuSamplerRelease, g_wg.s3d_samplers[i].sampler);
      g_wg.s3d_samplers[i].used = false;
    }
  }
  WG_SAFE_REL(wgpuTextureViewRelease, g_wg.s3d_dummy_cube_view);
  if (g_wg.s3d_dummy_cube_tex) { wgpuTextureDestroy(g_wg.s3d_dummy_cube_tex); wgpuTextureRelease(g_wg.s3d_dummy_cube_tex); g_wg.s3d_dummy_cube_tex = NULL; }
  WG_SAFE_REL(wgpuTextureViewRelease, g_wg.s3d_dummy_3d_view);
  if (g_wg.s3d_dummy_3d_tex) { wgpuTextureDestroy(g_wg.s3d_dummy_3d_tex); wgpuTextureRelease(g_wg.s3d_dummy_3d_tex); g_wg.s3d_dummy_3d_tex = NULL; }
  if (g_wg.s3d_dummy_vb) { wgpuBufferDestroy(g_wg.s3d_dummy_vb); wgpuBufferRelease(g_wg.s3d_dummy_vb); g_wg.s3d_dummy_vb = NULL; }

  WG_SAFE_REL(wgpuBindGroupRelease, g_wg.dummy_bg);
  WG_SAFE_REL(wgpuTextureViewRelease, g_wg.dummy_view);
  if (g_wg.dummy_tex) { wgpuTextureDestroy(g_wg.dummy_tex); wgpuTextureRelease(g_wg.dummy_tex); g_wg.dummy_tex = NULL; }
  WG_SAFE_REL(wgpuSamplerRelease, g_wg.samp_lin_clamp);
  WG_SAFE_REL(wgpuSamplerRelease, g_wg.samp_lin_repeat);
  WG_SAFE_REL(wgpuSamplerRelease, g_wg.samp_near_clamp);

  WG_SAFE_REL(wgpuBindGroupRelease, g_wg.bg_solid_uni);
  WG_SAFE_REL(wgpuBindGroupRelease, g_wg.bg_full_uni);
  WG_SAFE_REL(wgpuBindGroupRelease, g_wg.bg_post_uni);
  WG_SAFE_REL(wgpuBindGroupRelease, g_wg.bg_s3d_consts);

  WG_SAFE_REL(wgpuPipelineLayoutRelease, g_wg.pl_solid);
  WG_SAFE_REL(wgpuPipelineLayoutRelease, g_wg.pl_tex1);
  WG_SAFE_REL(wgpuPipelineLayoutRelease, g_wg.pl_tex2);
  WG_SAFE_REL(wgpuPipelineLayoutRelease, g_wg.pl_s3d_notex);

  WG_SAFE_REL(wgpuBindGroupLayoutRelease, g_wg.bgl_dyn_uni);
  WG_SAFE_REL(wgpuBindGroupLayoutRelease, g_wg.bgl_tex1);
  WG_SAFE_REL(wgpuBindGroupLayoutRelease, g_wg.bgl_tex2);
  WG_SAFE_REL(wgpuBindGroupLayoutRelease, g_wg.bgl_s3d_consts);

  WG_SAFE_REL(wgpuShaderModuleRelease, g_wg.mod_solid);
  WG_SAFE_REL(wgpuShaderModuleRelease, g_wg.mod_cover_full);
  WG_SAFE_REL(wgpuShaderModuleRelease, g_wg.mod_post1);
  WG_SAFE_REL(wgpuShaderModuleRelease, g_wg.mod_post2);

  if (g_wg.uni_buf) { wgpuBufferDestroy(g_wg.uni_buf); wgpuBufferRelease(g_wg.uni_buf); g_wg.uni_buf = NULL; }
  free(g_wg.uni_staging); g_wg.uni_staging = NULL;

  flush_deferred_releases();
  free(g_wg.defer_bufs); free(g_wg.defer_texs); free(g_wg.defer_views);
  g_wg.defer_bufs = NULL; g_wg.defer_texs = NULL; g_wg.defer_views = NULL;

  WG_SAFE_REL(wgpuQueueRelease, g_wg.queue);
  WG_SAFE_REL(wgpuDeviceRelease, g_wg.device);
  WG_SAFE_REL(wgpuAdapterRelease, g_wg.adapter);
  WG_SAFE_REL(wgpuSurfaceRelease, g_wg.surface);
  WG_SAFE_REL(wgpuInstanceRelease, g_wg.instance);

#if defined(_WIN32)
  if (g_wg.wic) { IWICImagingFactory_Release(g_wg.wic); g_wg.wic = NULL; }
  if (g_wg.com_inited) { CoUninitialize(); g_wg.com_inited = false; }
#endif
  memset(&g_wg, 0, sizeof(g_wg));
}
