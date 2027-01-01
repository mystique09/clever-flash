#ifndef CLEVER_FLASH_HOST_H
#define CLEVER_FLASH_HOST_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Fixed 121-byte telemetry packet matching `encodeTelemetry` in src/runtime/player.clvr */
typedef struct CfTelemetry {
  uint8_t  swf_version;
  uint8_t  is_avm2;
  uint8_t  playing;
  uint8_t  compression;
  uint32_t cur_frame;
  uint32_t total_frames;
  float    stage_w;
  float    stage_h;
  float    frame_rate;
  uint32_t active_nodes;
  uint32_t draw_calls;
  uint32_t visible_tris;
  uint32_t visible_curves;
  uint32_t cached_shapes;
  uint32_t cached_textures;
  uint64_t lru_used_bytes;
  uint64_t lru_peak_bytes;
  uint32_t lru_evictions;
  uint32_t swf_shapes_total;
  uint32_t swf_bitmaps_total;
  uint32_t swf_sprites_total;
  uint32_t avm1_tag_count;
  uint32_t avm2_abc_count;
  uint32_t state_bytes_len;
  uint8_t  vm_mode;
  uint32_t vm_trace_count;
  uint32_t vm_ops_executed;
  uint32_t audio_active_channels;
  uint32_t filter_pass_count;
  uint32_t stage3d_draw_calls;
  uint32_t child_swf_count;
  uint32_t pending_io_count;
} CfTelemetry;

/* Host CFIO v1 Engine Statistics */
typedef struct CfIoStats {
  uint32_t http_reqs;
  uint32_t file_reqs;
  uint32_t sock_events;
  uint32_t lso_loads;
  uint32_t lso_saves;
  uint32_t ext_calls;
  uint32_t nav_urls;
  uint32_t active_sockets;
} CfIoStats;

/* Direct3D 11 Renderer Lifecycle & Command-Buffer Execution (`CFGR` v1..3 + `CF3D` v1) */
bool cf_d3d11_init(void *hwnd_or_null, uint32_t width, uint32_t height, const char *shader_path);
bool cf_d3d11_resize(uint32_t width, uint32_t height);
void cf_d3d11_clear_resources(void);
bool cf_d3d11_execute_cmdbuf(const uint8_t *cmd, size_t cmd_len, bool present);
bool cf_d3d11_save_bmp(const char *path);
void cf_d3d11_shutdown(void);

/* Cross-Platform OpenGL 3.3 Core Renderer (`CFGR` v1..3, Linux + macOS fallback) */
bool cf_gl_init(uint32_t width, uint32_t height);
bool cf_gl_resize(uint32_t width, uint32_t height);
void cf_gl_clear_resources(void);
bool cf_gl_execute_cmdbuf(const uint8_t *cmd, size_t cmd_len, bool present);
bool cf_gl_save_bmp(const char *path);
void cf_gl_shutdown(void);

/* Cross-Platform Native wgpu Renderer (`CFGR` v1..3 + `CF3D` v2 AGAL->WGSL) */
typedef enum CfWgpuSurfaceKind {
  CF_WGPU_SURFACE_HEADLESS = 0,
  CF_WGPU_SURFACE_WIN32    = 1, /* p0 = HINSTANCE, p1 = HWND */
  CF_WGPU_SURFACE_METAL    = 2, /* p0 = CAMetalLayer* */
  CF_WGPU_SURFACE_XLIB     = 3  /* p0 = Display*, handle = (uint64_t)Window */
} CfWgpuSurfaceKind;

typedef struct CfWgpuSurfaceDesc {
  CfWgpuSurfaceKind kind;
  void             *p0;
  void             *p1;
  uint64_t          handle;
} CfWgpuSurfaceDesc;

bool        cf_wgpu_init(const CfWgpuSurfaceDesc *surf, uint32_t width, uint32_t height);
bool        cf_wgpu_resize(uint32_t width, uint32_t height);
void        cf_wgpu_clear_resources(void);
bool        cf_wgpu_execute_cmdbuf(const uint8_t *cmd, size_t cmd_len, bool present);
bool        cf_wgpu_save_bmp(const char *path);
const char *cf_wgpu_backend_label(void);
void        cf_wgpu_shutdown(void);

/* Native Windows winmm Audio Ring (44100 Hz, 2ch, 16-bit PCM) */
bool cf_audio_init(void);
void cf_audio_submit_pcm(const uint8_t *pcm_i16_stereo, size_t byte_len);
void cf_audio_reset(void);
void cf_audio_shutdown(void);

/* Live Native Windows CFIO v1 Host I/O Engine (WinHTTP + WinSock2 + File + .sol LSO) */
bool cf_io_init(const char *base_dir, bool offline, bool headless);
void cf_io_set_base_dir(const char *base_dir);
bool cf_io_fetch_url(const char *url, uint8_t **out_data, size_t *out_len, uint16_t *out_status);
void cf_io_queue_host_env_init(const char *swf_url, const char *flashvars_qs);
void cf_io_process_requests(const uint8_t *cfio_reqs, size_t len);
const uint8_t *cf_io_poll_responses(size_t *out_len);
void cf_io_get_stats(CfIoStats *out);
void cf_io_reset_sockets(void);
void cf_io_shutdown(void);

/* Telemetry & OS Utilities */
bool cf_decode_telemetry(const uint8_t *buf, size_t len, CfTelemetry *out);
void cf_query_memory_mb(double *working_set_mb, double *private_mb);
double cf_now_ms(void);

#ifdef __cplusplus
}
#endif

#endif /* CLEVER_FLASH_HOST_H */
