/*
 * CleverFlash v0.4.0 — Live Native Windows `CFIO` v1 Host I/O Engine
 * (host/src/cf_io.c)
 *
 * ZERO external DLLs — built exclusively on Windows system libraries:
 *   - Local file I/O (`file://...`, absolute paths, relative to `--base-dir` / SWF dir)
 *   - WinHTTP (`-lwinhttp`) for HTTP/HTTPS `URLLoader`, `URLStream`, `Loader.load()`,
 *     AVM1 `loadMovie`/`loadVariables`, and `NetConnection`
 *   - Non-blocking WinSock2 (`-lws2_32`) for up to 16 concurrent `Socket` & `XMLSocket`
 *     connections polled each frame via `select()`
 *   - Persistent Adobe `.sol` Local SharedObject storage on disk under
 *     `%LOCALAPPDATA%\CleverFlash\lso\<sanitized_name>.sol`
 *   - `ExternalInterface.call()` and `navigateToURL()` host bridges
 *
 * Wire contract matches `src/net/host_io.clvr` byte-for-byte.
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>

#include "cf_host.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- CFIO v1 Wire Constants ---- */

#define CFIO_MAGIC             0x4F494643u /* "CFIO" LE */
#define CFIO_VERSION           1u
#define CFIO_DIR_REQ           1u
#define CFIO_DIR_RESP          2u

#define IO_HTTP_GET            0u
#define IO_HTTP_POST           1u

#define IO_SOCK_EV_CONNECT     1u
#define IO_SOCK_EV_DATA        2u
#define IO_SOCK_EV_CLOSE       3u
#define IO_SOCK_EV_ERROR       4u

#define IO_REQ_HTTP            1u
#define IO_REQ_SOCK_CONNECT    2u
#define IO_REQ_SOCK_SEND       3u
#define IO_REQ_SOCK_CLOSE      4u
#define IO_REQ_LSO_LOAD        5u
#define IO_REQ_LSO_SAVE        6u
#define IO_REQ_EXT_CALL        7u
#define IO_REQ_NAV_URL         8u

#define IO_RESP_HTTP           1u
#define IO_RESP_SOCK_EVENT     2u
#define IO_RESP_LSO_DATA       3u
#define IO_RESP_EXT_RESULT     4u

#define CF_MAX_SOCKETS                    16u
#define CF_HTTP_WORKERS                   4u
#define CF_MAX_HTTP_BODY_BYTES            (32u * 1024u * 1024u)
#define CF_MAX_FILE_BYTES                 (64u * 1024u * 1024u)
#define CF_HTTP_PACE_HEAVY_THRESHOLD      (8u * 1024u)
#define CF_HTTP_PACE_MAX_HEAVY_PER_FRAME  2u
#define CF_HTTP_PACE_MAX_BYTES_PER_FRAME  (384u * 1024u)
#define CF_HTTP_CACHE_MAX_BYTES           (32u * 1024u * 1024u)
#define CF_HTTP_CACHE_MAX_ITEM            (4u * 1024u * 1024u)

/* ---- Dynamic Byte Buffer ---- */

typedef struct {
  uint8_t *data;
  size_t   len;
  size_t   cap;
} CfByteBuf;

static void bb_free(CfByteBuf *b) {
  free(b->data);
  b->data = NULL;
  b->len = 0;
  b->cap = 0;
}

static void bb_clear(CfByteBuf *b) {
  b->len = 0;
}

static bool bb_reserve(CfByteBuf *b, size_t extra) {
  if (extra > SIZE_MAX - b->len) return false;
  size_t need = b->len + extra;
  if (need <= b->cap) return true;
  size_t ncap = b->cap ? b->cap : 256u;
  while (ncap < need) {
    if (ncap > SIZE_MAX / 2u) { ncap = need; break; }
    ncap *= 2u;
  }
  uint8_t *np = (uint8_t *)realloc(b->data, ncap);
  if (!np) return false;
  b->data = np;
  b->cap = ncap;
  return true;
}

static bool bb_push_bytes(CfByteBuf *b, const void *src, size_t n) {
  if (n == 0u) return true;
  if (!bb_reserve(b, n)) return false;
  memcpy(b->data + b->len, src, n);
  b->len += n;
  return true;
}

static void bb_push_u8(CfByteBuf *b, uint8_t v) {
  bb_push_bytes(b, &v, 1u);
}

static void bb_push_u16_le(CfByteBuf *b, uint16_t v) {
  uint8_t tmp[2] = { (uint8_t)(v & 0xFFu), (uint8_t)((v >> 8) & 0xFFu) };
  bb_push_bytes(b, tmp, 2u);
}

static void bb_push_u32_le(CfByteBuf *b, uint32_t v) {
  uint8_t tmp[4] = {
    (uint8_t)(v & 0xFFu),
    (uint8_t)((v >> 8) & 0xFFu),
    (uint8_t)((v >> 16) & 0xFFu),
    (uint8_t)((v >> 24) & 0xFFu)
  };
  bb_push_bytes(b, tmp, 4u);
}

static void bb_push_str32(CfByteBuf *b, const char *s, size_t n) {
  bb_push_u32_le(b, (uint32_t)n);
  if (n > 0u && s) bb_push_bytes(b, s, n);
}

static void bb_push_bytes32(CfByteBuf *b, const uint8_t *p, size_t n) {
  bb_push_u32_le(b, (uint32_t)n);
  if (n > 0u && p) bb_push_bytes(b, p, n);
}

/* ---- Bounds-Checked Little-Endian Reader ---- */

typedef struct {
  const uint8_t *p;
  size_t         len;
  size_t         pos;
  bool           ok;
} IoRd;

static uint8_t io_rd_u8(IoRd *r) {
  if (!r->ok || r->pos + 1u > r->len) { r->ok = false; return 0u; }
  return r->p[r->pos++];
}

static uint16_t io_rd_u16(IoRd *r) {
  if (!r->ok || r->pos + 2u > r->len) { r->ok = false; return 0u; }
  uint16_t v = (uint16_t)r->p[r->pos] | ((uint16_t)r->p[r->pos + 1u] << 8);
  r->pos += 2u;
  return v;
}

static uint32_t io_rd_u32(IoRd *r) {
  if (!r->ok || r->pos + 4u > r->len) { r->ok = false; return 0u; }
  uint32_t v = (uint32_t)r->p[r->pos] |
               ((uint32_t)r->p[r->pos + 1u] << 8) |
               ((uint32_t)r->p[r->pos + 2u] << 16) |
               ((uint32_t)r->p[r->pos + 3u] << 24);
  r->pos += 4u;
  return v;
}

static const uint8_t *io_rd_bytes32(IoRd *r, uint32_t *out_len) {
  uint32_t n = io_rd_u32(r);
  if (!r->ok || n > r->len - r->pos) {
    r->ok = false;
    *out_len = 0u;
    return NULL;
  }
  const uint8_t *ptr = r->p + r->pos;
  r->pos += n;
  *out_len = n;
  return ptr;
}

static char *io_rd_str32_dup(IoRd *r, uint32_t *out_len) {
  uint32_t n = 0u;
  const uint8_t *ptr = io_rd_bytes32(r, &n);
  if (!r->ok) {
    if (out_len) *out_len = 0u;
    return NULL;
  }
  char *s = (char *)malloc((size_t)n + 1u);
  if (!s) {
    r->ok = false;
    if (out_len) *out_len = 0u;
    return NULL;
  }
  if (n > 0u && ptr) memcpy(s, ptr, n);
  s[n] = '\0';
  if (out_len) *out_len = n;
  return s;
}

/* ---- Socket Slot State ---- */

typedef struct {
  bool      used;
  bool      connecting;
  bool      connected;
  uint8_t   is_xml;
  uint32_t  req_id;
  uint32_t  owner_obj_id;
  SOCKET    sock;
  CfByteBuf xml_rx;
  CfByteBuf tx_buf;
} CfSockSlot;

/* ---- Async WinHTTP Worker Pool Types ---- */

typedef struct CfHttpJob {
  uint32_t          gen;
  uint32_t          req_id;
  uint8_t           method;
  uint8_t           owner_kind;
  uint32_t          owner_obj_id;
  char             *url;
  char             *content_type;
  uint8_t          *body;
  uint32_t          body_len;
  struct CfHttpJob *next;
} CfHttpJob;

typedef struct CfHttpDone {
  uint32_t           gen;
  uint32_t           req_id;
  uint8_t            owner_kind;
  uint32_t           owner_obj_id;
  uint16_t           status_code;
  uint8_t            ok;
  char              *url;
  uint8_t           *data;
  size_t             len;
  struct CfHttpDone *next;
} CfHttpDone;

typedef struct CfHttpCacheEntry {
  char                    *url;
  uint8_t                 *data;
  size_t                   len;
  struct CfHttpCacheEntry *prev;
  struct CfHttpCacheEntry *next;
} CfHttpCacheEntry;

static void free_http_job(CfHttpJob *j) {
  if (!j) return;
  free(j->url);
  free(j->content_type);
  free(j->body);
  free(j);
}

static void free_http_done(CfHttpDone *d) {
  if (!d) return;
  free(d->url);
  free(d->data);
  free(d);
}

/* ---- Global Host I/O Engine State ---- */

static struct {
  bool               inited;
  bool               offline;
  bool               headless;
  bool               wsa_ready;
  HINTERNET          winhttp_session;
  char               base_dir[MAX_PATH];
  char               lso_dir[MAX_PATH];
  CfSockSlot         sockets[CF_MAX_SOCKETS];
  CfByteBuf          stage_buf;   /* 10B reserved header + queued response items */
  uint32_t           stage_count;
  CfByteBuf          out_buf;     /* returned by cf_io_poll_responses */
  CfIoStats          stats;
  CRITICAL_SECTION   http_cs;
  CONDITION_VARIABLE http_cv;
  bool               http_cs_ready;
  bool               http_pool_started;
  bool               http_stop;
  uint32_t           http_gen;
  HANDLE             http_threads[CF_HTTP_WORKERS];
  CfHttpJob         *job_head;
  CfHttpJob         *job_tail;
  CfHttpDone        *done_head;
  CfHttpDone        *done_tail;
  CfHttpCacheEntry  *cache_head;
  CfHttpCacheEntry  *cache_tail;
  size_t             cache_bytes;
} g_io;

static bool is_cacheable_binary_asset(const uint8_t *data, size_t len) {
  if (!data || len < 4u || len > CF_HTTP_CACHE_MAX_ITEM) return false;
  if ((data[0] == 'F' || data[0] == 'C' || data[0] == 'Z') && data[1] == 'W' && data[2] == 'S') return true;
  if (data[0] == 0x89u && data[1] == 'P' && data[2] == 'N' && data[3] == 'G') return true;
  if (data[0] == 0xFFu && data[1] == 0xD8u && data[2] == 0xFFu) return true;
  return false;
}

static void http_cache_unlink_locked(CfHttpCacheEntry *e) {
  if (e->prev) e->prev->next = e->next;
  else g_io.cache_head = e->next;
  if (e->next) e->next->prev = e->prev;
  else g_io.cache_tail = e->prev;
  e->prev = NULL;
  e->next = NULL;
}

static void http_cache_push_front_locked(CfHttpCacheEntry *e) {
  e->prev = NULL;
  e->next = g_io.cache_head;
  if (g_io.cache_head) g_io.cache_head->prev = e;
  else g_io.cache_tail = e;
  g_io.cache_head = e;
}

static bool http_cache_lookup_locked(const char *url, CfByteBuf *out_rx) {
  if (!url || !url[0]) return false;
  for (CfHttpCacheEntry *e = g_io.cache_head; e; e = e->next) {
    if (strcmp(e->url, url) == 0) {
      if (e != g_io.cache_head) {
        http_cache_unlink_locked(e);
        http_cache_push_front_locked(e);
      }
      uint8_t *copy = (uint8_t *)malloc(e->len);
      if (!copy) return false;
      memcpy(copy, e->data, e->len);
      out_rx->data = copy;
      out_rx->len  = e->len;
      out_rx->cap  = e->len;
      return true;
    }
  }
  return false;
}

static void http_cache_insert_locked(const char *url, const uint8_t *data, size_t len) {
  if (!url || !url[0] || !is_cacheable_binary_asset(data, len)) return;
  for (CfHttpCacheEntry *e = g_io.cache_head; e; e = e->next) {
    if (strcmp(e->url, url) == 0) {
      http_cache_unlink_locked(e);
      g_io.cache_bytes -= e->len;
      free(e->url);
      free(e->data);
      free(e);
      break;
    }
  }
  while (g_io.cache_tail && g_io.cache_bytes + len > CF_HTTP_CACHE_MAX_BYTES) {
    CfHttpCacheEntry *victim = g_io.cache_tail;
    http_cache_unlink_locked(victim);
    g_io.cache_bytes -= victim->len;
    free(victim->url);
    free(victim->data);
    free(victim);
  }
  size_t ulen = strlen(url);
  CfHttpCacheEntry *e = (CfHttpCacheEntry *)calloc(1u, sizeof(CfHttpCacheEntry));
  if (!e) return;
  e->url  = (char *)malloc(ulen + 1u);
  e->data = (uint8_t *)malloc(len);
  if (!e->url || !e->data) {
    free(e->url);
    free(e->data);
    free(e);
    return;
  }
  memcpy(e->url, url, ulen + 1u);
  memcpy(e->data, data, len);
  e->len = len;
  http_cache_push_front_locked(e);
  g_io.cache_bytes += len;
}

static void http_cache_clear_locked(void) {
  CfHttpCacheEntry *e = g_io.cache_head;
  g_io.cache_head = NULL;
  g_io.cache_tail = NULL;
  g_io.cache_bytes = 0u;
  while (e) {
    CfHttpCacheEntry *n = e->next;
    free(e->url);
    free(e->data);
    free(e);
    e = n;
  }
}

static void ensure_stage_header(void) {
  if (g_io.stage_buf.len < 10u) {
    static const uint8_t zeros[10] = { 0 };
    bb_clear(&g_io.stage_buf);
    bb_push_bytes(&g_io.stage_buf, zeros, 10u);
    g_io.stage_count = 0u;
  }
}

/* ---- Response Emitters ---- */

static void emit_resp_http(uint32_t req_id, uint8_t owner_kind, uint32_t owner_obj_id,
                           uint16_t status_code, uint8_t ok,
                           const char *final_url, const uint8_t *body, size_t body_len) {
  ensure_stage_header();
  size_t url_len = final_url ? strlen(final_url) : 0u;
  bb_push_u8(&g_io.stage_buf, IO_RESP_HTTP);
  bb_push_u32_le(&g_io.stage_buf, req_id);
  bb_push_u8(&g_io.stage_buf, owner_kind);
  bb_push_u32_le(&g_io.stage_buf, owner_obj_id);
  bb_push_u16_le(&g_io.stage_buf, status_code);
  bb_push_u8(&g_io.stage_buf, ok);
  bb_push_str32(&g_io.stage_buf, final_url, url_len);
  bb_push_bytes32(&g_io.stage_buf, body, body_len);
  g_io.stage_count++;
}

static void emit_resp_sock_event(uint32_t req_id, uint8_t is_xml, uint32_t owner_obj_id,
                                 uint8_t ev_kind, const uint8_t *payload, size_t payload_len) {
  ensure_stage_header();
  bb_push_u8(&g_io.stage_buf, IO_RESP_SOCK_EVENT);
  bb_push_u32_le(&g_io.stage_buf, req_id);
  bb_push_u8(&g_io.stage_buf, is_xml);
  bb_push_u32_le(&g_io.stage_buf, owner_obj_id);
  bb_push_u8(&g_io.stage_buf, ev_kind);
  bb_push_bytes32(&g_io.stage_buf, payload, payload_len);
  g_io.stage_count++;
  g_io.stats.sock_events++;
}

static void emit_resp_lso_data(uint32_t req_id, uint32_t owner_obj_id,
                               uint8_t found, const uint8_t *sol_bytes, size_t sol_len) {
  ensure_stage_header();
  bb_push_u8(&g_io.stage_buf, IO_RESP_LSO_DATA);
  bb_push_u32_le(&g_io.stage_buf, req_id);
  bb_push_u32_le(&g_io.stage_buf, owner_obj_id);
  bb_push_u8(&g_io.stage_buf, found);
  bb_push_bytes32(&g_io.stage_buf, sol_bytes, sol_len);
  g_io.stage_count++;
}

static void emit_resp_ext_result(uint32_t req_id, uint8_t ok, const char *result_str) {
  ensure_stage_header();
  size_t rlen = result_str ? strlen(result_str) : 0u;
  bb_push_u8(&g_io.stage_buf, IO_RESP_EXT_RESULT);
  bb_push_u32_le(&g_io.stage_buf, req_id);
  bb_push_u8(&g_io.stage_buf, ok);
  bb_push_str32(&g_io.stage_buf, result_str, rlen);
  g_io.stage_count++;
}

/* ---- URL & Path Utilities ---- */

static bool starts_with_icase(const char *s, const char *prefix) {
  if (!s || !prefix) return false;
  while (*prefix) {
    if (tolower((unsigned char)*s) != tolower((unsigned char)*prefix)) return false;
    s++;
    prefix++;
  }
  return true;
}

static int hex_val(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

static void resolve_local_file_path(const char *url, char *out, size_t out_cap) {
  if (!out || out_cap == 0u) return;
  out[0] = '\0';
  if (!url || !url[0]) return;

  const char *p = url;
  if (starts_with_icase(p, "file:///")) {
    p += 8;
  } else if (starts_with_icase(p, "file://")) {
    p += 7;
  }

  /* Strip query/fragment and percent-decode into tmp */
  char clean[1024];
  size_t ci = 0u;
  while (*p && *p != '?' && *p != '#' && ci + 1u < sizeof(clean)) {
    if (*p == '%' && p[1] && p[2]) {
      int h0 = hex_val(p[1]);
      int h1 = hex_val(p[2]);
      if (h0 >= 0 && h1 >= 0) {
        clean[ci++] = (char)((h0 << 4) | h1);
        p += 3;
        continue;
      }
    }
    clean[ci++] = (*p == '/') ? '\\' : *p;
    p++;
  }
  clean[ci] = '\0';

  bool is_abs = false;
  if (ci >= 2u && isalpha((unsigned char)clean[0]) && clean[1] == ':') {
    is_abs = true;
  } else if (ci >= 2u && clean[0] == '\\' && clean[1] == '\\') {
    is_abs = true;
  } else if (ci >= 1u && clean[0] == '\\') {
    is_abs = true;
  }

  if (is_abs || g_io.base_dir[0] == '\0') {
    snprintf(out, out_cap, "%s", clean);
  } else {
    size_t blen = strlen(g_io.base_dir);
    bool has_sep = (blen > 0u && (g_io.base_dir[blen - 1u] == '\\' || g_io.base_dir[blen - 1u] == '/'));
    snprintf(out, out_cap, "%s%s%s", g_io.base_dir, has_sep ? "" : "\\", clean);
  }
}

static bool read_disk_file(const char *path, uint8_t **out_data, size_t *out_len) {
  *out_data = NULL;
  *out_len = 0u;
  if (!path || !path[0]) return false;
  FILE *f = fopen(path, "rb");
  if (!f) return false;
  if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
  long sz = ftell(f);
  if (sz < 0 || (size_t)sz > CF_MAX_FILE_BYTES) { fclose(f); return false; }
  if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return false; }
  uint8_t *buf = (uint8_t *)malloc(sz > 0 ? (size_t)sz : 1u);
  if (!buf) { fclose(f); return false; }
  size_t nr = (sz > 0) ? fread(buf, 1u, (size_t)sz, f) : 0u;
  fclose(f);
  *out_data = buf;
  *out_len = nr;
  return true;
}

/* ---- Local SharedObject (`.sol`) Persistence ---- */

static void init_lso_dir(void) {
  char base[MAX_PATH];
  DWORD n = GetEnvironmentVariableA("LOCALAPPDATA", base, (DWORD)sizeof(base));
  if (n > 0u && n < sizeof(base) - 32u) {
    char parent[MAX_PATH];
    snprintf(parent, sizeof(parent), "%s\\CleverFlash", base);
    CreateDirectoryA(parent, NULL);
    snprintf(g_io.lso_dir, sizeof(g_io.lso_dir), "%s\\CleverFlash\\lso", base);
    CreateDirectoryA(g_io.lso_dir, NULL);
  } else {
    snprintf(g_io.lso_dir, sizeof(g_io.lso_dir), "lso");
    CreateDirectoryA(g_io.lso_dir, NULL);
  }
}

static void build_lso_filepath(const char *name, char *out, size_t out_cap) {
  if (g_io.lso_dir[0] == '\0') init_lso_dir();
  char safe[160];
  size_t si = 0u;
  if (name) {
    for (size_t i = 0u; name[i] && si + 1u < sizeof(safe); i++) {
      unsigned char c = (unsigned char)name[i];
      if (isalnum(c) || c == '_' || c == '-') {
        safe[si++] = (char)c;
      } else if (c == '.' && si > 0u && safe[si - 1u] != '.') {
        safe[si++] = '.';
      } else {
        safe[si++] = '_';
      }
    }
  }
  while (si > 0u && safe[si - 1u] == '.') si--;
  if (si == 0u) {
    snprintf(safe, sizeof(safe), "default");
  } else {
    safe[si] = '\0';
  }
  snprintf(out, out_cap, "%s\\%s.sol", g_io.lso_dir, safe);
}

static void handle_lso_load(uint32_t req_id, uint32_t owner_obj_id, const char *name) {
  g_io.stats.lso_loads++;
  char path[MAX_PATH + 200];
  build_lso_filepath(name, path, sizeof(path));
  uint8_t *data = NULL;
  size_t len = 0u;
  if (read_disk_file(path, &data, &len) && len > 0u) {
    emit_resp_lso_data(req_id, owner_obj_id, 1u, data, len);
  } else {
    emit_resp_lso_data(req_id, owner_obj_id, 0u, NULL, 0u);
  }
  free(data);
}

static void handle_lso_save(const char *name, const uint8_t *sol_bytes, size_t sol_len) {
  g_io.stats.lso_saves++;
  char path[MAX_PATH + 200];
  build_lso_filepath(name, path, sizeof(path));
  FILE *f = fopen(path, "wb");
  if (!f) {
    init_lso_dir();
    f = fopen(path, "wb");
  }
  if (f) {
    if (sol_len > 0u && sol_bytes) {
      fwrite(sol_bytes, 1u, sol_len, f);
    }
    fclose(f);
  }
}

/* ---- HTTP/HTTPS (WinHTTP) & Local File Handler ---- */

static HINTERNET ensure_winhttp_session(void) {
  if (g_io.winhttp_session) return g_io.winhttp_session;
  g_io.winhttp_session = WinHttpOpen(
    L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) CleverFlash/1.0",
    WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
    WINHTTP_NO_PROXY_NAME,
    WINHTTP_NO_PROXY_BYPASS,
    0);
  if (g_io.winhttp_session) {
    if (g_io.headless) {
      WinHttpSetTimeouts(g_io.winhttp_session, 10000, 10000, 10000, 10000);
    } else {
      WinHttpSetTimeouts(g_io.winhttp_session, 5000, 8000, 10000, 15000);
    }
  }
  return g_io.winhttp_session;
}

static wchar_t *utf8_to_wide(const char *s) {
  if (!s) return NULL;
  int wlen = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
  if (wlen <= 0) return NULL;
  wchar_t *w = (wchar_t *)malloc((size_t)wlen * sizeof(wchar_t));
  if (!w) return NULL;
  MultiByteToWideChar(CP_UTF8, 0, s, -1, w, wlen);
  return w;
}

static void resolve_http_relative_url(const char *base_url, const char *rel, char *out, size_t out_cap) {
  if (!out || out_cap == 0u) return;
  out[0] = '\0';
  if (!rel || !rel[0]) return;
  if (starts_with_icase(rel, "http://") || starts_with_icase(rel, "https://")) {
    snprintf(out, out_cap, "%s", rel);
    return;
  }
  if (!base_url || !(starts_with_icase(base_url, "http://") || starts_with_icase(base_url, "https://"))) {
    snprintf(out, out_cap, "%s", rel);
    return;
  }
  if (rel[0] == '/') {
    const char *scheme_end = strstr(base_url, "://");
    const char *host_start = scheme_end ? (scheme_end + 3) : base_url;
    const char *slash = strchr(host_start, '/');
    size_t origin_len = slash ? (size_t)(slash - base_url) : strlen(base_url);
    snprintf(out, out_cap, "%.*s%s", (int)origin_len, base_url, rel);
  } else {
    size_t blen = strlen(base_url);
    bool has_sep = (blen > 0u && base_url[blen - 1u] == '/');
    snprintf(out, out_cap, "%s%s%s", base_url, has_sep ? "" : "/", rel);
  }
}

static bool winhttp_do_request(uint8_t method, const char *url,
                               const char *content_type, const uint8_t *body, uint32_t body_len,
                               CfByteBuf *out_rx, uint16_t *out_status) {
  if (out_status) *out_status = 0u;
  HINTERNET hSess = ensure_winhttp_session();
  wchar_t *wurl = utf8_to_wide(url);
  if (!hSess || !wurl) {
    free(wurl);
    return false;
  }

  wchar_t host[256];
  wchar_t path_buf[2048];
  URL_COMPONENTSW uc;
  memset(&uc, 0, sizeof(uc));
  uc.dwStructSize = (DWORD)sizeof(uc);
  uc.lpszHostName = host;
  uc.dwHostNameLength = (DWORD)(sizeof(host) / sizeof(host[0]));
  uc.lpszUrlPath = path_buf;
  uc.dwUrlPathLength = (DWORD)(sizeof(path_buf) / sizeof(path_buf[0]));

  HINTERNET hConn = NULL;
  HINTERNET hReq = NULL;
  uint16_t status_code = 0u;
  bool ok = false;

  if (!WinHttpCrackUrl(wurl, 0u, 0u, &uc)) goto done;
  bool is_https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
  INTERNET_PORT port = uc.nPort ? uc.nPort : (is_https ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT);
  const wchar_t *req_path = (uc.dwUrlPathLength > 0u) ? path_buf : L"/";

  hConn = WinHttpConnect(hSess, host, port, 0u);
  if (!hConn) goto done;

  const wchar_t *verb = (method == IO_HTTP_POST) ? L"POST" : L"GET";
  DWORD flags = is_https ? WINHTTP_FLAG_SECURE : 0u;
  hReq = WinHttpOpenRequest(hConn, verb, req_path, NULL, WINHTTP_NO_REFERER,
                            WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
  if (!hReq) goto done;

  if (content_type && content_type[0]) {
    char hdr_utf8[512];
    snprintf(hdr_utf8, sizeof(hdr_utf8), "Content-Type: %s\r\n", content_type);
    wchar_t *whdr = utf8_to_wide(hdr_utf8);
    if (whdr) {
      WinHttpAddRequestHeaders(hReq, whdr, (DWORD)-1L,
                               WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
      free(whdr);
    }
  }

  LPVOID send_ptr = (body && body_len > 0u) ? (LPVOID)body : WINHTTP_NO_REQUEST_DATA;
  if (!WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0u,
                          send_ptr, body_len, body_len, 0u)) {
    goto done;
  }
  if (!WinHttpReceiveResponse(hReq, NULL)) goto done;

  DWORD sc = 0u;
  DWORD sc_sz = (DWORD)sizeof(sc);
  if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                          WINHTTP_HEADER_NAME_BY_INDEX, &sc, &sc_sz, WINHTTP_NO_HEADER_INDEX)) {
    status_code = (uint16_t)(sc & 0xFFFFu);
  }

  for (;;) {
    DWORD avail = 0u;
    if (!WinHttpQueryDataAvailable(hReq, &avail) || avail == 0u) break;
    if (out_rx->len >= CF_MAX_HTTP_BODY_BYTES) break;
    DWORD to_read = avail;
    if (to_read > CF_MAX_HTTP_BODY_BYTES - out_rx->len) {
      to_read = (DWORD)(CF_MAX_HTTP_BODY_BYTES - out_rx->len);
    }
    if (!bb_reserve(out_rx, to_read)) break;
    DWORD got = 0u;
    if (!WinHttpReadData(hReq, out_rx->data + out_rx->len, to_read, &got) || got == 0u) break;
    out_rx->len += got;
  }

  ok = (status_code >= 200u && status_code < 400u);

done:
  if (hReq) WinHttpCloseHandle(hReq);
  if (hConn) WinHttpCloseHandle(hConn);
  free(wurl);
  if (out_status) *out_status = status_code;
  return ok;
}

bool cf_io_fetch_url(const char *url, uint8_t **out_data, size_t *out_len, uint16_t *out_status) {
  if (out_data) *out_data = NULL;
  if (out_len) *out_len = 0u;
  if (out_status) *out_status = 0u;
  if (!url || !(starts_with_icase(url, "http://") || starts_with_icase(url, "https://"))) return false;
  if (!g_io.inited) cf_io_init(NULL, false, false);
  if (g_io.offline) return false;
  CfByteBuf rx = { NULL, 0u, 0u };
  uint16_t sc = 0u;
  bool ok = winhttp_do_request(IO_HTTP_GET, url, NULL, NULL, 0u, &rx, &sc);
  if (out_status) *out_status = sc;
  if (!ok || rx.len == 0u) {
    bb_free(&rx);
    return false;
  }
  if (out_data) *out_data = rx.data; else free(rx.data);
  if (out_len) *out_len = rx.len;
  return true;
}

static void bb_push_json_escaped(CfByteBuf *b, const char *s, size_t n) {
  bb_push_u8(b, '"');
  for (size_t i = 0u; i < n; i++) {
    unsigned char c = (unsigned char)s[i];
    if (c == '"' || c == '\\') { bb_push_u8(b, '\\'); bb_push_u8(b, c); }
    else if (c == '\n') { bb_push_bytes(b, "\\n", 2u); }
    else if (c == '\r') { bb_push_bytes(b, "\\r", 2u); }
    else if (c == '\t') { bb_push_bytes(b, "\\t", 2u); }
    else if (c >= 0x20u) { bb_push_u8(b, c); }
  }
  bb_push_u8(b, '"');
}

static void url_decode_str(const char *s, size_t n, CfByteBuf *out) {
  for (size_t i = 0u; i < n; i++) {
    if (s[i] == '%' && i + 2u < n) {
      int h0 = hex_val(s[i + 1u]), h1 = hex_val(s[i + 2u]);
      if (h0 >= 0 && h1 >= 0) {
        bb_push_u8(out, (uint8_t)((h0 << 4) | h1));
        i += 2u;
        continue;
      }
    }
    bb_push_u8(out, (uint8_t)(s[i] == '+' ? ' ' : s[i]));
  }
}

void cf_io_queue_host_env_init(const char *swf_url, const char *flashvars_qs) {
  if (!g_io.inited) cf_io_init(NULL, false, false);
  bool is_remote = swf_url && (starts_with_icase(swf_url, "http://") || starts_with_icase(swf_url, "https://"));
  CfByteBuf jb = { NULL, 0u, 0u };
  bb_push_bytes(&jb, "{\"playerType\":\"StandAlone\",\"sandboxType\":", 41u);
  if (is_remote) bb_push_bytes(&jb, "\"remote\"", 8u);
  else bb_push_bytes(&jb, "\"localWithNetwork\"", 18u);
  if (swf_url && swf_url[0]) {
    bb_push_bytes(&jb, ",\"url\":", 7u);
    bb_push_json_escaped(&jb, swf_url, strlen(swf_url));
  }
  bb_push_bytes(&jb, ",\"parameters\":{", 15u);
  if (flashvars_qs && flashvars_qs[0]) {
    const char *p = flashvars_qs;
    bool first = true;
    while (*p) {
      const char *amp = strchr(p, '&');
      size_t seg_len = amp ? (size_t)(amp - p) : strlen(p);
      if (seg_len > 0u) {
        const char *eq = (const char *)memchr(p, '=', seg_len);
        size_t klen = eq ? (size_t)(eq - p) : seg_len;
        const char *vptr = eq ? (eq + 1) : "";
        size_t vlen = eq ? (seg_len - klen - 1u) : 0u;
        if (klen > 0u) {
          CfByteBuf kb = { NULL, 0u, 0u }, vb = { NULL, 0u, 0u };
          url_decode_str(p, klen, &kb);
          url_decode_str(vptr, vlen, &vb);
          if (!first) bb_push_u8(&jb, ',');
          first = false;
          bb_push_json_escaped(&jb, (const char *)kb.data, kb.len);
          bb_push_u8(&jb, ':');
          bb_push_json_escaped(&jb, (const char *)vb.data, vb.len);
          bb_free(&kb);
          bb_free(&vb);
        }
      }
      if (!amp) break;
      p = amp + 1;
    }
  }
  bb_push_bytes(&jb, "}}", 2u);
  bb_push_u8(&jb, 0u);
  emit_resp_ext_result(0xFFFFFFFFu, 1u, (const char *)jb.data);
  bb_free(&jb);
}

static DWORD WINAPI http_worker_proc(LPVOID param) {
  (void)param;
  for (;;) {
    EnterCriticalSection(&g_io.http_cs);
    while (!g_io.http_stop && !g_io.job_head) {
      SleepConditionVariableCS(&g_io.http_cv, &g_io.http_cs, INFINITE);
    }
    if (g_io.http_stop) {
      LeaveCriticalSection(&g_io.http_cs);
      break;
    }
    CfHttpJob *job = g_io.job_head;
    g_io.job_head = job->next;
    if (!g_io.job_head) g_io.job_tail = NULL;
    uint32_t cur_gen = g_io.http_gen;
    LeaveCriticalSection(&g_io.http_cs);

    if (job->gen != cur_gen) {
      free_http_job(job);
      continue;
    }

    CfByteBuf rx = { NULL, 0u, 0u };
    uint16_t status_code = 0u;
    bool ok = false;
    bool from_cache = false;
    if (job->method == IO_HTTP_GET && job->url) {
      EnterCriticalSection(&g_io.http_cs);
      from_cache = http_cache_lookup_locked(job->url, &rx);
      LeaveCriticalSection(&g_io.http_cs);
      if (from_cache) {
        status_code = 200u;
        ok = true;
      }
    }
    if (!from_cache) {
      ok = winhttp_do_request(job->method, job->url, job->content_type,
                              job->body, job->body_len, &rx, &status_code);
    }

    CfHttpDone *done = (CfHttpDone *)calloc(1u, sizeof(CfHttpDone));
    if (done) {
      done->gen          = job->gen;
      done->req_id       = job->req_id;
      done->owner_kind   = job->owner_kind;
      done->owner_obj_id = job->owner_obj_id;
      done->status_code  = status_code;
      done->ok           = ok ? 1u : 0u;
      done->url          = job->url;
      job->url           = NULL;
      done->data         = rx.data;
      done->len          = rx.len;
      done->next         = NULL;

      EnterCriticalSection(&g_io.http_cs);
      if (!from_cache && job->method == IO_HTTP_GET && ok && status_code == 200u &&
          done->url && is_cacheable_binary_asset(done->data, done->len)) {
        http_cache_insert_locked(done->url, done->data, done->len);
      }
      if (!g_io.http_stop && done->gen == g_io.http_gen) {
        if (g_io.done_tail) g_io.done_tail->next = done;
        else g_io.done_head = done;
        g_io.done_tail = done;
        done = NULL;
      }
      LeaveCriticalSection(&g_io.http_cs);
      if (done) free_http_done(done);
    } else {
      bb_free(&rx);
    }
    free_http_job(job);
  }
  return 0;
}

static bool ensure_http_pool(void) {
  if (!g_io.http_cs_ready) {
    InitializeCriticalSection(&g_io.http_cs);
    InitializeConditionVariable(&g_io.http_cv);
    g_io.http_cs_ready = true;
  }
  if (g_io.http_pool_started) return true;
  /* Create shared WinHTTP session on main thread before workers start */
  if (!ensure_winhttp_session()) return false;
  g_io.http_stop = false;
  for (uint32_t i = 0u; i < CF_HTTP_WORKERS; i++) {
    g_io.http_threads[i] = CreateThread(NULL, 0u, http_worker_proc, NULL, 0u, NULL);
  }
  g_io.http_pool_started = true;
  return true;
}

static void drain_async_http_responses(void) {
  if (!g_io.http_cs_ready) return;
  CfHttpDone *list = NULL;
  uint32_t cur_gen = 0u;
  EnterCriticalSection(&g_io.http_cs);
  cur_gen = g_io.http_gen;
  if (g_io.headless) {
    list = g_io.done_head;
    g_io.done_head = NULL;
    g_io.done_tail = NULL;
  } else {
    CfHttpDone *deliver_tail = NULL;
    CfHttpDone *prev = NULL;
    CfHttpDone *cur = g_io.done_head;
    uint32_t heavy_count = 0u;
    size_t heavy_bytes = 0u;
    bool heavy_full = false;
    while (cur) {
      CfHttpDone *next = cur->next;
      bool take = false;
      if (cur->gen != cur_gen || cur->len <= CF_HTTP_PACE_HEAVY_THRESHOLD) {
        take = true;
      } else if (!heavy_full) {
        if (heavy_count == 0u ||
            (heavy_count < CF_HTTP_PACE_MAX_HEAVY_PER_FRAME &&
             cur->len <= CF_HTTP_PACE_MAX_BYTES_PER_FRAME - heavy_bytes)) {
          take = true;
          heavy_count++;
          heavy_bytes += cur->len;
          if (heavy_count >= CF_HTTP_PACE_MAX_HEAVY_PER_FRAME ||
              heavy_bytes >= CF_HTTP_PACE_MAX_BYTES_PER_FRAME) {
            heavy_full = true;
          }
        } else {
          heavy_full = true;
        }
      }
      if (take) {
        if (prev) prev->next = next;
        else g_io.done_head = next;
        if (!next) g_io.done_tail = prev;
        cur->next = NULL;
        if (deliver_tail) deliver_tail->next = cur;
        else list = cur;
        deliver_tail = cur;
      } else {
        prev = cur;
      }
      cur = next;
    }
  }
  LeaveCriticalSection(&g_io.http_cs);

  while (list) {
    CfHttpDone *d = list;
    list = d->next;
    if (d->gen == cur_gen) {
      emit_resp_http(d->req_id, d->owner_kind, d->owner_obj_id,
                     d->status_code, d->ok, d->url ? d->url : "", d->data, d->len);
    }
    free_http_done(d);
  }
}

static void handle_http_req(uint32_t req_id, uint8_t method, uint8_t owner_kind,
                            uint32_t owner_obj_id, const char *url,
                            const char *content_type, const uint8_t *body, uint32_t body_len) {
  bool base_is_http = starts_with_icase(g_io.base_dir, "http://") || starts_with_icase(g_io.base_dir, "https://");
  bool is_explicit_file = starts_with_icase(url, "file://");
  bool is_network = starts_with_icase(url, "http://") || starts_with_icase(url, "https://") ||
                    (base_is_http && !is_explicit_file && url && url[0]);

  if (!is_network) {
    /* Local disk file read */
    g_io.stats.file_reqs++;
    char path[1536];
    resolve_local_file_path(url, path, sizeof(path));
    uint8_t *data = NULL;
    size_t len = 0u;
    if (read_disk_file(path, &data, &len)) {
      emit_resp_http(req_id, owner_kind, owner_obj_id, 200u, 1u, url, data, len);
    } else {
      emit_resp_http(req_id, owner_kind, owner_obj_id, 404u, 0u, url, NULL, 0u);
    }
    free(data);
    return;
  }

  char resolved_url[2048];
  resolve_http_relative_url(g_io.base_dir, url, resolved_url, sizeof(resolved_url));

  g_io.stats.http_reqs++;
  if (g_io.offline) {
    emit_resp_http(req_id, owner_kind, owner_obj_id, 0u, 0u, resolved_url, NULL, 0u);
    return;
  }

  /* Interactive GUI mode: dispatch HTTP asynchronously on worker pool so the Win32
   * message loop, D3D11 rendering, and active TCP socket polling NEVER stall on network I/O! */
  if (!g_io.headless && ensure_http_pool()) {
    CfHttpJob *job = (CfHttpJob *)calloc(1u, sizeof(CfHttpJob));
    if (job) {
      size_t ulen = strlen(resolved_url);
      size_t clen = content_type ? strlen(content_type) : 0u;
      job->url = (char *)malloc(ulen + 1u);
      job->content_type = clen > 0u ? (char *)malloc(clen + 1u) : NULL;
      job->body = (body && body_len > 0u) ? (uint8_t *)malloc(body_len) : NULL;
      if (job->url && (clen == 0u || job->content_type) && (body_len == 0u || !body || job->body)) {
        memcpy(job->url, resolved_url, ulen + 1u);
        if (clen > 0u) memcpy(job->content_type, content_type, clen + 1u);
        if (body && body_len > 0u) memcpy(job->body, body, body_len);
        job->req_id       = req_id;
        job->method       = method;
        job->owner_kind   = owner_kind;
        job->owner_obj_id = owner_obj_id;
        job->body_len     = (body && body_len > 0u) ? body_len : 0u;
        EnterCriticalSection(&g_io.http_cs);
        job->gen = g_io.http_gen;
        if (g_io.job_tail) g_io.job_tail->next = job;
        else g_io.job_head = job;
        g_io.job_tail = job;
        LeaveCriticalSection(&g_io.http_cs);
        WakeConditionVariable(&g_io.http_cv);
        return;
      }
      free_http_job(job);
    }
  }

  CfByteBuf rx = { NULL, 0u, 0u };
  uint16_t status_code = 0u;
  bool ok = winhttp_do_request(method, resolved_url, content_type, body, body_len, &rx, &status_code);
  emit_resp_http(req_id, owner_kind, owner_obj_id, status_code, ok ? 1u : 0u, resolved_url, rx.data, rx.len);
  bb_free(&rx);
}

/* ---- Non-Blocking WinSock2 Engine (Socket + XMLSocket) ---- */

static bool ensure_wsa(void) {
  if (g_io.wsa_ready) return true;
  WSADATA wd;
  if (WSAStartup(MAKEWORD(2, 2), &wd) == 0) {
    g_io.wsa_ready = true;
    return true;
  }
  return false;
}

static void close_sock_slot(CfSockSlot *s) {
  if (!s) return;
  if (s->sock != INVALID_SOCKET && s->sock != 0) {
    closesocket(s->sock);
  }
  bb_free(&s->xml_rx);
  bb_free(&s->tx_buf);
  memset(s, 0, sizeof(*s));
  s->sock = INVALID_SOCKET;
}

static CfSockSlot *find_sock_by_owner(uint32_t owner_obj_id) {
  for (uint32_t i = 0u; i < CF_MAX_SOCKETS; i++) {
    if (g_io.sockets[i].used && g_io.sockets[i].owner_obj_id == owner_obj_id) {
      return &g_io.sockets[i];
    }
  }
  return NULL;
}

static void handle_sock_connect(uint32_t req_id, uint8_t is_xml, uint32_t owner_obj_id,
                                const char *host, uint16_t port) {
  if (g_io.offline || !host || !host[0] || port == 0u || !ensure_wsa()) {
    emit_resp_sock_event(req_id, is_xml, owner_obj_id, IO_SOCK_EV_ERROR, NULL, 0u);
    return;
  }

  CfSockSlot *existing = find_sock_by_owner(owner_obj_id);
  if (existing) close_sock_slot(existing);

  CfSockSlot *slot = NULL;
  for (uint32_t i = 0u; i < CF_MAX_SOCKETS; i++) {
    if (!g_io.sockets[i].used) { slot = &g_io.sockets[i]; break; }
  }
  if (!slot) {
    emit_resp_sock_event(req_id, is_xml, owner_obj_id, IO_SOCK_EV_ERROR, NULL, 0u);
    return;
  }

  char port_str[16];
  snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);
  struct addrinfo hints;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_protocol = IPPROTO_TCP;

  struct addrinfo *res = NULL;
  if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) {
    emit_resp_sock_event(req_id, is_xml, owner_obj_id, IO_SOCK_EV_ERROR, NULL, 0u);
    return;
  }

  SOCKET s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (s == INVALID_SOCKET) {
    freeaddrinfo(res);
    emit_resp_sock_event(req_id, is_xml, owner_obj_id, IO_SOCK_EV_ERROR, NULL, 0u);
    return;
  }

  u_long nonblock = 1u;
  ioctlsocket(s, (long)FIONBIO, &nonblock);
  int nodelay = 1;
  setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&nodelay, (int)sizeof(nodelay));

  int rc = connect(s, res->ai_addr, (int)res->ai_addrlen);
  freeaddrinfo(res);

  if (rc == 0) {
    slot->used = true;
    slot->connecting = false;
    slot->connected = true;
    slot->is_xml = is_xml;
    slot->req_id = req_id;
    slot->owner_obj_id = owner_obj_id;
    slot->sock = s;
    emit_resp_sock_event(req_id, is_xml, owner_obj_id, IO_SOCK_EV_CONNECT, NULL, 0u);
  } else {
    int err = WSAGetLastError();
    if (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS) {
      slot->used = true;
      slot->connecting = true;
      slot->connected = false;
      slot->is_xml = is_xml;
      slot->req_id = req_id;
      slot->owner_obj_id = owner_obj_id;
      slot->sock = s;
    } else {
      closesocket(s);
      emit_resp_sock_event(req_id, is_xml, owner_obj_id, IO_SOCK_EV_ERROR, NULL, 0u);
    }
  }
}

static bool drain_sock_tx(CfSockSlot *slot) {
  if (!slot || !slot->connected || slot->tx_buf.len == 0u) return true;
  size_t sent_total = 0u;
  while (sent_total < slot->tx_buf.len) {
    size_t remain = slot->tx_buf.len - sent_total;
    int chunk = remain > 65536u ? 65536 : (int)remain;
    int n = send(slot->sock, (const char *)(slot->tx_buf.data + sent_total), chunk, 0);
    if (n > 0) {
      sent_total += (size_t)n;
    } else {
      int err = WSAGetLastError();
      if (err == WSAEWOULDBLOCK) break;
      uint32_t rid = slot->req_id;
      uint8_t is_xml = slot->is_xml;
      uint32_t oid = slot->owner_obj_id;
      close_sock_slot(slot);
      emit_resp_sock_event(rid, is_xml, oid, IO_SOCK_EV_ERROR, NULL, 0u);
      return false;
    }
  }
  if (sent_total > 0u) {
    size_t rem = slot->tx_buf.len - sent_total;
    if (rem > 0u) {
      memmove(slot->tx_buf.data, slot->tx_buf.data + sent_total, rem);
    }
    slot->tx_buf.len = rem;
  }
  return true;
}

static void handle_sock_send(uint32_t owner_obj_id, const uint8_t *payload, uint32_t len) {
  CfSockSlot *slot = find_sock_by_owner(owner_obj_id);
  if (!slot || (!slot->connected && !slot->connecting) || !payload || len == 0u) return;

  if (slot->connecting || slot->tx_buf.len > 0u) {
    if (!bb_push_bytes(&slot->tx_buf, payload, (size_t)len)) {
      uint32_t rid = slot->req_id;
      uint8_t is_xml = slot->is_xml;
      uint32_t oid = slot->owner_obj_id;
      close_sock_slot(slot);
      emit_resp_sock_event(rid, is_xml, oid, IO_SOCK_EV_ERROR, NULL, 0u);
    }
    return;
  }

  size_t sent_total = 0u;
  while (sent_total < len) {
    size_t remain = (size_t)len - sent_total;
    int chunk = remain > 65536u ? 65536 : (int)remain;
    int n = send(slot->sock, (const char *)(payload + sent_total), chunk, 0);
    if (n > 0) {
      sent_total += (size_t)n;
    } else {
      int err = WSAGetLastError();
      if (err == WSAEWOULDBLOCK) {
        if (!bb_push_bytes(&slot->tx_buf, payload + sent_total, (size_t)len - sent_total)) {
          uint32_t rid = slot->req_id;
          uint8_t is_xml = slot->is_xml;
          uint32_t oid = slot->owner_obj_id;
          close_sock_slot(slot);
          emit_resp_sock_event(rid, is_xml, oid, IO_SOCK_EV_ERROR, NULL, 0u);
        }
        return;
      }
      uint32_t rid = slot->req_id;
      uint8_t is_xml = slot->is_xml;
      uint32_t oid = slot->owner_obj_id;
      close_sock_slot(slot);
      emit_resp_sock_event(rid, is_xml, oid, IO_SOCK_EV_ERROR, NULL, 0u);
      return;
    }
  }
}

static void handle_sock_close(uint32_t req_id, uint8_t is_xml, uint32_t owner_obj_id) {
  CfSockSlot *slot = find_sock_by_owner(owner_obj_id);
  if (slot) {
    uint32_t rid = slot->req_id ? slot->req_id : req_id;
    uint8_t x = slot->is_xml;
    close_sock_slot(slot);
    emit_resp_sock_event(rid, x, owner_obj_id, IO_SOCK_EV_CLOSE, NULL, 0u);
  }
}

static void flush_xml_messages(CfSockSlot *slot) {
  size_t start = 0u;
  for (size_t i = 0u; i < slot->xml_rx.len; i++) {
    if (slot->xml_rx.data[i] == 0u) {
      size_t msg_len = i - start;
      emit_resp_sock_event(slot->req_id, 1u, slot->owner_obj_id,
                           IO_SOCK_EV_DATA, slot->xml_rx.data + start, msg_len);
      start = i + 1u;
    }
  }
  if (start > 0u) {
    size_t rem = slot->xml_rx.len - start;
    if (rem > 0u) memmove(slot->xml_rx.data, slot->xml_rx.data + start, rem);
    slot->xml_rx.len = rem;
  }
}

static void poll_active_sockets(void) {
  if (!g_io.wsa_ready) return;

  fd_set rfds, wfds, efds;
  FD_ZERO(&rfds);
  FD_ZERO(&wfds);
  FD_ZERO(&efds);

  uint32_t active = 0u;
  for (uint32_t i = 0u; i < CF_MAX_SOCKETS; i++) {
    CfSockSlot *s = &g_io.sockets[i];
    if (!s->used || s->sock == INVALID_SOCKET) continue;
    active++;
    if (s->connecting) {
      FD_SET(s->sock, &wfds);
      FD_SET(s->sock, &efds);
    } else if (s->connected) {
      FD_SET(s->sock, &rfds);
      if (s->tx_buf.len > 0u) {
        FD_SET(s->sock, &wfds);
      }
    }
  }
  g_io.stats.active_sockets = active;
  if (active == 0u) return;

  struct timeval tv0 = { 0, 0 };
  int ready = select(0, &rfds, &wfds, &efds, &tv0);
  if (ready <= 0) return;

  uint8_t tmp[8192];
  for (uint32_t i = 0u; i < CF_MAX_SOCKETS; i++) {
    CfSockSlot *s = &g_io.sockets[i];
    if (!s->used || s->sock == INVALID_SOCKET) continue;

    if (s->connecting) {
      if (FD_ISSET(s->sock, &efds)) {
        uint32_t rid = s->req_id, oid = s->owner_obj_id;
        uint8_t x = s->is_xml;
        close_sock_slot(s);
        emit_resp_sock_event(rid, x, oid, IO_SOCK_EV_ERROR, NULL, 0u);
        continue;
      }
      if (FD_ISSET(s->sock, &wfds)) {
        int so_err = 0;
        int slen = (int)sizeof(so_err);
        if (getsockopt(s->sock, SOL_SOCKET, SO_ERROR, (char *)&so_err, &slen) == 0 && so_err == 0) {
          int nodelay = 1;
          setsockopt(s->sock, IPPROTO_TCP, TCP_NODELAY, (const char *)&nodelay, (int)sizeof(nodelay));
          s->connecting = false;
          s->connected = true;
          emit_resp_sock_event(s->req_id, s->is_xml, s->owner_obj_id, IO_SOCK_EV_CONNECT, NULL, 0u);
          if (s->tx_buf.len > 0u) {
            drain_sock_tx(s);
          }
        } else {
          uint32_t rid = s->req_id, oid = s->owner_obj_id;
          uint8_t x = s->is_xml;
          close_sock_slot(s);
          emit_resp_sock_event(rid, x, oid, IO_SOCK_EV_ERROR, NULL, 0u);
        }
      }
      continue;
    }

    if (s->connected && s->tx_buf.len > 0u && FD_ISSET(s->sock, &wfds)) {
      if (!drain_sock_tx(s)) continue;
    }

    if (s->connected && FD_ISSET(s->sock, &rfds)) {
      for (int iter = 0; iter < 8; iter++) {
        int n = recv(s->sock, (char *)tmp, (int)sizeof(tmp), 0);
        if (n > 0) {
          if (s->is_xml) {
            bb_push_bytes(&s->xml_rx, tmp, (size_t)n);
            flush_xml_messages(s);
          } else {
            emit_resp_sock_event(s->req_id, 0u, s->owner_obj_id, IO_SOCK_EV_DATA, tmp, (size_t)n);
          }
        } else if (n == 0) {
          uint32_t rid = s->req_id, oid = s->owner_obj_id;
          uint8_t x = s->is_xml;
          close_sock_slot(s);
          emit_resp_sock_event(rid, x, oid, IO_SOCK_EV_CLOSE, NULL, 0u);
          break;
        } else {
          int err = WSAGetLastError();
          if (err != WSAEWOULDBLOCK) {
            uint32_t rid = s->req_id, oid = s->owner_obj_id;
            uint8_t x = s->is_xml;
            close_sock_slot(s);
            emit_resp_sock_event(rid, x, oid, IO_SOCK_EV_ERROR, NULL, 0u);
          }
          break;
        }
      }
    }
  }
}

/* ---- Public API ---- */

bool cf_io_init(const char *base_dir, bool offline, bool headless) {
  memset(&g_io, 0, sizeof(g_io));
  for (uint32_t i = 0u; i < CF_MAX_SOCKETS; i++) {
    g_io.sockets[i].sock = INVALID_SOCKET;
  }
  g_io.offline = offline;
  g_io.headless = headless;
  if (base_dir && base_dir[0]) {
    snprintf(g_io.base_dir, sizeof(g_io.base_dir), "%s", base_dir);
  }
  init_lso_dir();
  g_io.inited = true;
  return true;
}

void cf_io_set_base_dir(const char *base_dir) {
  if (base_dir && base_dir[0]) {
    snprintf(g_io.base_dir, sizeof(g_io.base_dir), "%s", base_dir);
  } else {
    g_io.base_dir[0] = '\0';
  }
}

void cf_io_process_requests(const uint8_t *cfio_reqs, size_t len) {
  if (!g_io.inited) cf_io_init(NULL, false, false);
  if (!cfio_reqs || len < 10u) return;

  IoRd r = { cfio_reqs, len, 0u, true };
  uint32_t magic = io_rd_u32(&r);
  uint8_t  ver   = io_rd_u8(&r);
  uint8_t  dir   = io_rd_u8(&r);
  uint32_t count = io_rd_u32(&r);
  if (!r.ok || magic != CFIO_MAGIC || ver != CFIO_VERSION || dir != CFIO_DIR_REQ) {
    return;
  }

  for (uint32_t idx = 0u; idx < count && r.ok && r.pos < r.len; idx++) {
    uint8_t k = io_rd_u8(&r);
    if (!r.ok) break;

    if (k == IO_REQ_HTTP) {
      uint32_t req_id = io_rd_u32(&r);
      uint8_t  method = io_rd_u8(&r);
      uint8_t  owner_kind = io_rd_u8(&r);
      uint32_t owner_obj_id = io_rd_u32(&r);
      char    *url = io_rd_str32_dup(&r, NULL);
      char    *ctype = io_rd_str32_dup(&r, NULL);
      uint32_t body_len = 0u;
      const uint8_t *body = io_rd_bytes32(&r, &body_len);
      if (r.ok && url) {
        handle_http_req(req_id, method, owner_kind, owner_obj_id,
                        url, ctype ? ctype : "", body, body_len);
      }
      free(url);
      free(ctype);
    } else if (k == IO_REQ_SOCK_CONNECT) {
      uint32_t req_id = io_rd_u32(&r);
      uint8_t  is_xml = io_rd_u8(&r);
      uint32_t owner_obj_id = io_rd_u32(&r);
      char    *host = io_rd_str32_dup(&r, NULL);
      uint16_t port = io_rd_u16(&r);
      if (r.ok && host) {
        handle_sock_connect(req_id, is_xml, owner_obj_id, host, port);
      }
      free(host);
    } else if (k == IO_REQ_SOCK_SEND) {
      (void)io_rd_u32(&r); /* reqId */
      (void)io_rd_u8(&r);  /* isXml */
      uint32_t owner_obj_id = io_rd_u32(&r);
      uint32_t plen = 0u;
      const uint8_t *payload = io_rd_bytes32(&r, &plen);
      if (r.ok) {
        handle_sock_send(owner_obj_id, payload, plen);
      }
    } else if (k == IO_REQ_SOCK_CLOSE) {
      uint32_t req_id = io_rd_u32(&r);
      uint8_t  is_xml = io_rd_u8(&r);
      uint32_t owner_obj_id = io_rd_u32(&r);
      if (r.ok) {
        handle_sock_close(req_id, is_xml, owner_obj_id);
      }
    } else if (k == IO_REQ_LSO_LOAD) {
      uint32_t req_id = io_rd_u32(&r);
      uint32_t owner_obj_id = io_rd_u32(&r);
      char    *name = io_rd_str32_dup(&r, NULL);
      char    *local_path = io_rd_str32_dup(&r, NULL);
      if (r.ok && name) {
        handle_lso_load(req_id, owner_obj_id, name);
      }
      free(name);
      free(local_path);
    } else if (k == IO_REQ_LSO_SAVE) {
      (void)io_rd_u32(&r); /* reqId */
      char    *name = io_rd_str32_dup(&r, NULL);
      char    *local_path = io_rd_str32_dup(&r, NULL);
      uint32_t slen = 0u;
      const uint8_t *sol = io_rd_bytes32(&r, &slen);
      if (r.ok && name) {
        handle_lso_save(name, sol, slen);
      }
      free(name);
      free(local_path);
    } else if (k == IO_REQ_EXT_CALL) {
      uint32_t req_id = io_rd_u32(&r);
      char    *fn_name = io_rd_str32_dup(&r, NULL);
      char    *args_json = io_rd_str32_dup(&r, NULL);
      if (r.ok) {
        g_io.stats.ext_calls++;
        printf("[ext] %s(%s)\n", fn_name ? fn_name : "", args_json ? args_json : "");
        fflush(stdout);
        emit_resp_ext_result(req_id, 1u, "ok");
      }
      free(fn_name);
      free(args_json);
    } else if (k == IO_REQ_NAV_URL) {
      char *url = io_rd_str32_dup(&r, NULL);
      char *win = io_rd_str32_dup(&r, NULL);
      if (r.ok) {
        g_io.stats.nav_urls++;
        printf("[nav] %s (window=%s)\n", url ? url : "", win ? win : "");
        fflush(stdout);
      }
      free(url);
      free(win);
    } else {
      break;
    }
  }
}

const uint8_t *cf_io_poll_responses(size_t *out_len) {
  if (!g_io.inited) {
    if (out_len) *out_len = 0u;
    return NULL;
  }
  drain_async_http_responses();
  poll_active_sockets();

  if (g_io.stage_count == 0u || g_io.stage_buf.len <= 10u) {
    if (out_len) *out_len = 0u;
    return NULL;
  }

  /* Patch 10-byte CFIO v1 response header at offset 0 */
  uint8_t *hdr = g_io.stage_buf.data;
  hdr[0] = (uint8_t)(CFIO_MAGIC & 0xFFu);
  hdr[1] = (uint8_t)((CFIO_MAGIC >> 8) & 0xFFu);
  hdr[2] = (uint8_t)((CFIO_MAGIC >> 16) & 0xFFu);
  hdr[3] = (uint8_t)((CFIO_MAGIC >> 24) & 0xFFu);
  hdr[4] = (uint8_t)CFIO_VERSION;
  hdr[5] = (uint8_t)CFIO_DIR_RESP;
  hdr[6] = (uint8_t)(g_io.stage_count & 0xFFu);
  hdr[7] = (uint8_t)((g_io.stage_count >> 8) & 0xFFu);
  hdr[8] = (uint8_t)((g_io.stage_count >> 16) & 0xFFu);
  hdr[9] = (uint8_t)((g_io.stage_count >> 24) & 0xFFu);

  /* Swap stage_buf -> out_buf cleanly without extra copy */
  CfByteBuf tmp = g_io.out_buf;
  g_io.out_buf = g_io.stage_buf;
  g_io.stage_buf = tmp;
  bb_clear(&g_io.stage_buf);
  g_io.stage_count = 0u;

  if (out_len) *out_len = g_io.out_buf.len;
  return g_io.out_buf.data;
}

void cf_io_get_stats(CfIoStats *out) {
  if (out) *out = g_io.stats;
}

void cf_io_reset_sockets(void) {
  for (uint32_t i = 0u; i < CF_MAX_SOCKETS; i++) {
    if (g_io.sockets[i].used) {
      close_sock_slot(&g_io.sockets[i]);
    }
  }
  g_io.stats.active_sockets = 0u;
  if (g_io.http_cs_ready) {
    EnterCriticalSection(&g_io.http_cs);
    g_io.http_gen++;
    CfHttpJob *jobs = g_io.job_head;
    g_io.job_head = NULL;
    g_io.job_tail = NULL;
    CfHttpDone *dones = g_io.done_head;
    g_io.done_head = NULL;
    g_io.done_tail = NULL;
    LeaveCriticalSection(&g_io.http_cs);
    while (jobs) { CfHttpJob *n = jobs->next; free_http_job(jobs); jobs = n; }
    while (dones) { CfHttpDone *n = dones->next; free_http_done(dones); dones = n; }
  }
  bb_clear(&g_io.stage_buf);
  g_io.stage_count = 0u;
}

void cf_io_shutdown(void) {
  cf_io_reset_sockets();
  if (g_io.http_pool_started && g_io.http_cs_ready) {
    EnterCriticalSection(&g_io.http_cs);
    g_io.http_stop = true;
    WakeAllConditionVariable(&g_io.http_cv);
    LeaveCriticalSection(&g_io.http_cs);
    HANDLE wait_h[CF_HTTP_WORKERS];
    DWORD wait_n = 0u;
    for (uint32_t i = 0u; i < CF_HTTP_WORKERS; i++) {
      if (g_io.http_threads[i]) wait_h[wait_n++] = g_io.http_threads[i];
    }
    if (wait_n > 0u) {
      WaitForMultipleObjects(wait_n, wait_h, TRUE, 3000u);
    }
    for (uint32_t i = 0u; i < CF_HTTP_WORKERS; i++) {
      if (g_io.http_threads[i]) {
        CloseHandle(g_io.http_threads[i]);
        g_io.http_threads[i] = NULL;
      }
    }
    g_io.http_pool_started = false;
  }
  if (g_io.http_cs_ready) {
    EnterCriticalSection(&g_io.http_cs);
    http_cache_clear_locked();
    LeaveCriticalSection(&g_io.http_cs);
    DeleteCriticalSection(&g_io.http_cs);
    g_io.http_cs_ready = false;
  }
  if (g_io.winhttp_session) {
    WinHttpCloseHandle(g_io.winhttp_session);
    g_io.winhttp_session = NULL;
  }
  if (g_io.wsa_ready) {
    WSACleanup();
    g_io.wsa_ready = false;
  }
  bb_free(&g_io.stage_buf);
  bb_free(&g_io.out_buf);
  g_io.inited = false;
}
