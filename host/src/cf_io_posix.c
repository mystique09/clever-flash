/*
 * CleverFlash v1.0.0 — POSIX Native `CFIO` v1 Host I/O Engine + Telemetry & OS Utils
 * (host/src/cf_io_posix.c — Linux & macOS)
 *
 * Implements the exact `CFIO` v1 wire contract (`src/net/host_io.clvr`):
 *   - Async 4-thread pthread HTTP/HTTPS worker pool via `libcurl` (`-lcurl`)
 *   - Non-blocking POSIX TCP sockets (`select`, `TCP_NODELAY`) for `Socket` & `XMLSocket`
 *   - Persistent Adobe `.sol` Local SharedObject storage
 *   - Monotonic high-resolution clock (`cf_now_ms`), RSS memory query, and 121B telemetry decoder
 */

#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "cf_host.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#include <mach/mach.h>
#endif

#include <curl/curl.h>

/* ---- CFIO v1 Wire Constants ---- */

#define CFIO_MAGIC             0x4F494643u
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
  b->len = 0u;
  b->cap = 0u;
}

static void bb_clear(CfByteBuf *b) { b->len = 0u; }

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

static void bb_push_u8(CfByteBuf *b, uint8_t v) { bb_push_bytes(b, &v, 1u); }

static void bb_push_u16_le(CfByteBuf *b, uint16_t v) {
  uint8_t t[2] = { (uint8_t)(v & 0xFFu), (uint8_t)((v >> 8) & 0xFFu) };
  bb_push_bytes(b, t, 2u);
}

static void bb_push_u32_le(CfByteBuf *b, uint32_t v) {
  uint8_t t[4] = {
    (uint8_t)(v & 0xFFu), (uint8_t)((v >> 8) & 0xFFu),
    (uint8_t)((v >> 16) & 0xFFu), (uint8_t)((v >> 24) & 0xFFu)
  };
  bb_push_bytes(b, t, 4u);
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
  if (!r->ok) { if (out_len) *out_len = 0u; return NULL; }
  char *s = (char *)malloc((size_t)n + 1u);
  if (!s) { r->ok = false; if (out_len) *out_len = 0u; return NULL; }
  if (n > 0u && ptr) memcpy(s, ptr, n);
  s[n] = '\0';
  if (out_len) *out_len = n;
  return s;
}

/* ---- Socket & Async HTTP Worker Types ---- */

typedef struct {
  bool      used;
  bool      connecting;
  bool      connected;
  uint8_t   is_xml;
  uint32_t  req_id;
  uint32_t  owner_obj_id;
  int       fd;
  CfByteBuf xml_rx;
  CfByteBuf tx_buf;
} CfSockSlot;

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
  free(j->url); free(j->content_type); free(j->body); free(j);
}

static void free_http_done(CfHttpDone *d) {
  if (!d) return;
  free(d->url); free(d->data); free(d);
}

static struct {
  bool            inited;
  bool            offline;
  bool            headless;
  bool            curl_ready;
  char            base_dir[1024];
  char            lso_dir[1024];
  CfSockSlot      sockets[CF_MAX_SOCKETS];
  CfByteBuf       stage_buf;
  uint32_t        stage_count;
  CfByteBuf       out_buf;
  CfIoStats       stats;
  pthread_mutex_t http_mtx;
  pthread_cond_t  http_cv;
  bool            http_sync_ready;
  bool            http_pool_started;
  bool            http_stop;
  uint32_t        http_gen;
  pthread_t       http_threads[CF_HTTP_WORKERS];
  CfHttpJob        *job_head;
  CfHttpJob        *job_tail;
  CfHttpDone       *done_head;
  CfHttpDone       *done_tail;
  CfHttpCacheEntry *cache_head;
  CfHttpCacheEntry *cache_tail;
  size_t            cache_bytes;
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

static bool starts_with_icase(const char *s, const char *prefix) {
  if (!s || !prefix) return false;
  while (*prefix) {
    if (tolower((unsigned char)*s) != tolower((unsigned char)*prefix)) return false;
    s++; prefix++;
  }
  return true;
}

static int hex_val(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

static void mkdir_p(const char *path) {
  char tmp[1024];
  snprintf(tmp, sizeof(tmp), "%s", path);
  size_t n = strlen(tmp);
  for (size_t i = 1u; i < n; i++) {
    if (tmp[i] == '/') {
      tmp[i] = '\0';
      mkdir(tmp, 0755);
      tmp[i] = '/';
    }
  }
  mkdir(tmp, 0755);
}

static void init_lso_dir(void) {
  const char *home = getenv("HOME");
  if (!home || !home[0]) home = "/tmp";
#ifdef __APPLE__
  snprintf(g_io.lso_dir, sizeof(g_io.lso_dir), "%s/Library/Application Support/CleverFlash/lso", home);
#else
  const char *xdg = getenv("XDG_DATA_HOME");
  if (xdg && xdg[0]) {
    snprintf(g_io.lso_dir, sizeof(g_io.lso_dir), "%s/CleverFlash/lso", xdg);
  } else {
    snprintf(g_io.lso_dir, sizeof(g_io.lso_dir), "%s/.local/share/CleverFlash/lso", home);
  }
#endif
  mkdir_p(g_io.lso_dir);
}

static void build_lso_filepath(const char *name, char *out, size_t cap) {
  char safe[200];
  size_t j = 0u;
  if (name) {
    for (size_t i = 0u; name[i] && j + 1u < sizeof(safe); i++) {
      unsigned char c = (unsigned char)name[i];
      safe[j++] = (isalnum(c) || c == '_' || c == '-' || c == '.') ? (char)c : '_';
    }
  }
  if (j == 0u) { safe[j++] = 'd'; safe[j++] = 'e'; safe[j++] = 'f'; }
  safe[j] = '\0';
  snprintf(out, cap, "%s/%s.sol", g_io.lso_dir, safe);
}

static bool read_disk_file(const char *path, uint8_t **out_data, size_t *out_len) {
  *out_data = NULL;
  *out_len = 0u;
  FILE *f = fopen(path, "rb");
  if (!f) return false;
  if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
  long sz = ftell(f);
  if (sz < 0 || (size_t)sz > CF_MAX_FILE_BYTES) { fclose(f); return false; }
  if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return false; }
  uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1u);
  if (!buf) { fclose(f); return false; }
  size_t nr = (sz > 0) ? fread(buf, 1u, (size_t)sz, f) : 0u;
  fclose(f);
  buf[nr] = 0u;
  *out_data = buf;
  *out_len = nr;
  return true;
}

static void resolve_local_file_path(const char *url, char *out, size_t cap) {
  if (!url || !url[0]) { out[0] = '\0'; return; }
  const char *p = url;
  if (starts_with_icase(p, "file://")) p += 7;
  if (p[0] == '/') {
    snprintf(out, cap, "%s", p);
  } else if (g_io.base_dir[0]) {
    snprintf(out, cap, "%s/%s", g_io.base_dir, p);
  } else {
    snprintf(out, cap, "%s", p);
  }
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

/* ---- HTTP/HTTPS via libcurl ---- */

static size_t curl_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
  CfByteBuf *rx = (CfByteBuf *)userdata;
  size_t total = size * nmemb;
  if (total == 0u) return 0u;
  if (rx->len >= CF_MAX_HTTP_BODY_BYTES) return 0u;
  size_t allow = CF_MAX_HTTP_BODY_BYTES - rx->len;
  size_t take = total < allow ? total : allow;
  if (!bb_push_bytes(rx, ptr, take)) return 0u;
  return take;
}

static bool curl_do_request(uint8_t method, const char *url,
                            const char *content_type, const uint8_t *body, uint32_t body_len,
                            CfByteBuf *out_rx, uint16_t *out_status) {
  if (out_status) *out_status = 0u;
  if (!g_io.curl_ready) {
    curl_global_init(CURL_GLOBAL_DEFAULT);
    g_io.curl_ready = true;
  }
  CURL *c = curl_easy_init();
  if (!c) return false;
  struct curl_slist *hdrs = NULL;
  curl_easy_setopt(c, CURLOPT_URL, url);
  curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(c, CURLOPT_MAXREDIRS, 8L);
  curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, g_io.headless ? 10L : 8L);
  curl_easy_setopt(c, CURLOPT_TIMEOUT, g_io.headless ? 20L : 25L);
  curl_easy_setopt(c, CURLOPT_USERAGENT, "Mozilla/5.0 CleverFlash/1.0");
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curl_write_cb);
  curl_easy_setopt(c, CURLOPT_WRITEDATA, out_rx);
  if (method == IO_HTTP_POST) {
    curl_easy_setopt(c, CURLOPT_POST, 1L);
    curl_easy_setopt(c, CURLOPT_POSTFIELDS, body ? (const char *)body : "");
    curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)body_len);
  }
  if (content_type && content_type[0]) {
    char hbuf[512];
    snprintf(hbuf, sizeof(hbuf), "Content-Type: %s", content_type);
    hdrs = curl_slist_append(hdrs, hbuf);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs);
  }
  CURLcode res = curl_easy_perform(c);
  long code = 0;
  if (res == CURLE_OK) {
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
  }
  if (hdrs) curl_slist_free_all(hdrs);
  curl_easy_cleanup(c);
  if (out_status) *out_status = (uint16_t)(code & 0xFFFF);
  return (res == CURLE_OK && code >= 200 && code < 400);
}

static void *http_worker_proc(void *arg) {
  (void)arg;
  for (;;) {
    pthread_mutex_lock(&g_io.http_mtx);
    while (!g_io.http_stop && !g_io.job_head) {
      pthread_cond_wait(&g_io.http_cv, &g_io.http_mtx);
    }
    if (g_io.http_stop) {
      pthread_mutex_unlock(&g_io.http_mtx);
      break;
    }
    CfHttpJob *job = g_io.job_head;
    g_io.job_head = job->next;
    if (!g_io.job_head) g_io.job_tail = NULL;
    uint32_t cur_gen = g_io.http_gen;
    pthread_mutex_unlock(&g_io.http_mtx);

    if (job->gen != cur_gen) { free_http_job(job); continue; }

    CfByteBuf rx = { NULL, 0u, 0u };
    uint16_t status_code = 0u;
    bool ok = false;
    bool from_cache = false;
    if (job->method == IO_HTTP_GET && job->url) {
      pthread_mutex_lock(&g_io.http_mtx);
      from_cache = http_cache_lookup_locked(job->url, &rx);
      pthread_mutex_unlock(&g_io.http_mtx);
      if (from_cache) {
        status_code = 200u;
        ok = true;
      }
    }
    if (!from_cache) {
      ok = curl_do_request(job->method, job->url, job->content_type,
                           job->body, job->body_len, &rx, &status_code);
    }
    CfHttpDone *done = (CfHttpDone *)calloc(1u, sizeof(CfHttpDone));
    if (done) {
      done->gen = job->gen;
      done->req_id = job->req_id;
      done->owner_kind = job->owner_kind;
      done->owner_obj_id = job->owner_obj_id;
      done->status_code = status_code;
      done->ok = ok ? 1u : 0u;
      done->url = job->url; job->url = NULL;
      done->data = rx.data; done->len = rx.len;
      pthread_mutex_lock(&g_io.http_mtx);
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
      pthread_mutex_unlock(&g_io.http_mtx);
      if (done) free_http_done(done);
    } else {
      bb_free(&rx);
    }
    free_http_job(job);
  }
  return NULL;
}

static bool ensure_http_pool(void) {
  if (!g_io.http_sync_ready) {
    pthread_mutex_init(&g_io.http_mtx, NULL);
    pthread_cond_init(&g_io.http_cv, NULL);
    g_io.http_sync_ready = true;
  }
  if (g_io.http_pool_started) return true;
  if (!g_io.curl_ready) {
    curl_global_init(CURL_GLOBAL_DEFAULT);
    g_io.curl_ready = true;
  }
  g_io.http_stop = false;
  for (uint32_t i = 0u; i < CF_HTTP_WORKERS; i++) {
    pthread_create(&g_io.http_threads[i], NULL, http_worker_proc, NULL);
  }
  g_io.http_pool_started = true;
  return true;
}

static void drain_async_http_responses(void) {
  if (!g_io.http_sync_ready) return;
  CfHttpDone *list = NULL;
  uint32_t cur_gen = 0u;
  pthread_mutex_lock(&g_io.http_mtx);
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
  pthread_mutex_unlock(&g_io.http_mtx);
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

bool cf_io_fetch_url(const char *url, uint8_t **out_data, size_t *out_len, uint16_t *out_status) {
  if (out_data) *out_data = NULL;
  if (out_len) *out_len = 0u;
  if (out_status) *out_status = 0u;
  if (!url || !(starts_with_icase(url, "http://") || starts_with_icase(url, "https://"))) return false;
  if (!g_io.inited) cf_io_init(NULL, false, false);
  if (g_io.offline) return false;
  CfByteBuf rx = { NULL, 0u, 0u };
  uint16_t sc = 0u;
  bool ok = curl_do_request(IO_HTTP_GET, url, NULL, NULL, 0u, &rx, &sc);
  if (out_status) *out_status = sc;
  if (!ok || rx.len == 0u) { bb_free(&rx); return false; }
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
          bb_free(&kb); bb_free(&vb);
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

static void handle_http_req(uint32_t req_id, uint8_t method, uint8_t owner_kind,
                            uint32_t owner_obj_id, const char *url,
                            const char *content_type, const uint8_t *body, uint32_t body_len) {
  bool base_is_http = starts_with_icase(g_io.base_dir, "http://") || starts_with_icase(g_io.base_dir, "https://");
  bool is_explicit_file = starts_with_icase(url, "file://");
  bool is_network = starts_with_icase(url, "http://") || starts_with_icase(url, "https://") ||
                    (base_is_http && !is_explicit_file && url && url[0]);

  if (!is_network) {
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
        job->req_id = req_id;
        job->method = method;
        job->owner_kind = owner_kind;
        job->owner_obj_id = owner_obj_id;
        job->body_len = (body && body_len > 0u) ? body_len : 0u;
        pthread_mutex_lock(&g_io.http_mtx);
        job->gen = g_io.http_gen;
        if (g_io.job_tail) g_io.job_tail->next = job;
        else g_io.job_head = job;
        g_io.job_tail = job;
        pthread_cond_signal(&g_io.http_cv);
        pthread_mutex_unlock(&g_io.http_mtx);
        return;
      }
      free_http_job(job);
    }
  }

  CfByteBuf rx = { NULL, 0u, 0u };
  uint16_t status_code = 0u;
  bool ok = curl_do_request(method, resolved_url, content_type, body, body_len, &rx, &status_code);
  emit_resp_http(req_id, owner_kind, owner_obj_id, status_code, ok ? 1u : 0u, resolved_url, rx.data, rx.len);
  bb_free(&rx);
}

/* ---- Non-Blocking POSIX TCP Sockets ---- */

static void close_sock_slot(CfSockSlot *s) {
  if (!s) return;
  if (s->fd >= 0) close(s->fd);
  bb_free(&s->xml_rx);
  bb_free(&s->tx_buf);
  memset(s, 0, sizeof(*s));
  s->fd = -1;
}

static CfSockSlot *find_sock_by_owner(uint32_t owner_obj_id) {
  for (uint32_t i = 0u; i < CF_MAX_SOCKETS; i++) {
    if (g_io.sockets[i].used && g_io.sockets[i].owner_obj_id == owner_obj_id) return &g_io.sockets[i];
  }
  return NULL;
}

static bool drain_sock_tx(CfSockSlot *s) {
  while (s->tx_buf.len > 0u) {
    ssize_t n = send(s->fd, s->tx_buf.data, s->tx_buf.len, 0);
    if (n > 0) {
      size_t rem = s->tx_buf.len - (size_t)n;
      if (rem > 0u) memmove(s->tx_buf.data, s->tx_buf.data + n, rem);
      s->tx_buf.len = rem;
    } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
      return true;
    } else {
      uint32_t rid = s->req_id, oid = s->owner_obj_id;
      uint8_t x = s->is_xml;
      close_sock_slot(s);
      emit_resp_sock_event(rid, x, oid, IO_SOCK_EV_ERROR, NULL, 0u);
      return false;
    }
  }
  return true;
}

static void flush_xml_messages(CfSockSlot *s) {
  size_t start = 0u;
  for (size_t i = 0u; i < s->xml_rx.len; i++) {
    if (s->xml_rx.data[i] == 0u) {
      emit_resp_sock_event(s->req_id, 1u, s->owner_obj_id, IO_SOCK_EV_DATA,
                           s->xml_rx.data + start, i - start);
      start = i + 1u;
    }
  }
  if (start > 0u) {
    size_t rem = s->xml_rx.len - start;
    if (rem > 0u) memmove(s->xml_rx.data, s->xml_rx.data + start, rem);
    s->xml_rx.len = rem;
  }
}

static void handle_sock_connect(uint32_t req_id, uint8_t is_xml, uint32_t owner_obj_id,
                                const char *host, uint16_t port) {
  if (g_io.offline || !host || !host[0] || port == 0u) {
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

  struct addrinfo hints, *res = NULL;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  char port_str[16];
  snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);
  if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) {
    emit_resp_sock_event(req_id, is_xml, owner_obj_id, IO_SOCK_EV_ERROR, NULL, 0u);
    return;
  }

  int fd = -1;
  bool connected_now = false;
  bool connecting_now = false;
  for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
    fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd < 0) continue;
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
    if (rc == 0) { connected_now = true; break; }
    if (errno == EINPROGRESS) { connecting_now = true; break; }
    close(fd);
    fd = -1;
  }
  freeaddrinfo(res);

  if (fd < 0) {
    emit_resp_sock_event(req_id, is_xml, owner_obj_id, IO_SOCK_EV_ERROR, NULL, 0u);
    return;
  }

  slot->used = true;
  slot->connecting = connecting_now;
  slot->connected = connected_now;
  slot->is_xml = is_xml;
  slot->req_id = req_id;
  slot->owner_obj_id = owner_obj_id;
  slot->fd = fd;
  if (connected_now) {
    int nodelay = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    emit_resp_sock_event(req_id, is_xml, owner_obj_id, IO_SOCK_EV_CONNECT, NULL, 0u);
  }
}

static void handle_sock_send(uint32_t owner_obj_id, const uint8_t *payload, uint32_t len) {
  CfSockSlot *s = find_sock_by_owner(owner_obj_id);
  if (!s || len == 0u || !payload) return;
  bb_push_bytes(&s->tx_buf, payload, len);
  if (s->connected) drain_sock_tx(s);
}

static void handle_sock_close(uint32_t req_id, uint8_t is_xml, uint32_t owner_obj_id) {
  CfSockSlot *s = find_sock_by_owner(owner_obj_id);
  if (s) {
    close_sock_slot(s);
    emit_resp_sock_event(req_id, is_xml, owner_obj_id, IO_SOCK_EV_CLOSE, NULL, 0u);
  }
}

static void poll_active_sockets(void) {
  fd_set rfds, wfds, efds;
  FD_ZERO(&rfds); FD_ZERO(&wfds); FD_ZERO(&efds);
  int maxfd = -1;
  uint32_t active = 0u;
  for (uint32_t i = 0u; i < CF_MAX_SOCKETS; i++) {
    CfSockSlot *s = &g_io.sockets[i];
    if (!s->used || s->fd < 0) continue;
    active++;
    if (s->connecting) {
      FD_SET(s->fd, &wfds);
      FD_SET(s->fd, &efds);
    } else if (s->connected) {
      FD_SET(s->fd, &rfds);
      if (s->tx_buf.len > 0u) FD_SET(s->fd, &wfds);
    }
    if (s->fd > maxfd) maxfd = s->fd;
  }
  g_io.stats.active_sockets = active;
  if (maxfd < 0) return;

  struct timeval tv = { 0, 0 };
  if (select(maxfd + 1, &rfds, &wfds, &efds, &tv) <= 0) return;

  uint8_t tmp[16384];
  for (uint32_t i = 0u; i < CF_MAX_SOCKETS; i++) {
    CfSockSlot *s = &g_io.sockets[i];
    if (!s->used || s->fd < 0) continue;
    if (s->connecting) {
      if (FD_ISSET(s->fd, &efds)) {
        uint32_t rid = s->req_id, oid = s->owner_obj_id; uint8_t x = s->is_xml;
        close_sock_slot(s);
        emit_resp_sock_event(rid, x, oid, IO_SOCK_EV_ERROR, NULL, 0u);
        continue;
      }
      if (FD_ISSET(s->fd, &wfds)) {
        int so_err = 0; socklen_t slen = sizeof(so_err);
        if (getsockopt(s->fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 && so_err == 0) {
          int nodelay = 1;
          setsockopt(s->fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
          s->connecting = false;
          s->connected = true;
          emit_resp_sock_event(s->req_id, s->is_xml, s->owner_obj_id, IO_SOCK_EV_CONNECT, NULL, 0u);
          if (s->tx_buf.len > 0u) drain_sock_tx(s);
        } else {
          uint32_t rid = s->req_id, oid = s->owner_obj_id; uint8_t x = s->is_xml;
          close_sock_slot(s);
          emit_resp_sock_event(rid, x, oid, IO_SOCK_EV_ERROR, NULL, 0u);
        }
      }
      continue;
    }
    if (s->connected && s->tx_buf.len > 0u && FD_ISSET(s->fd, &wfds)) {
      if (!drain_sock_tx(s)) continue;
    }
    if (s->connected && FD_ISSET(s->fd, &rfds)) {
      for (int iter = 0; iter < 8; iter++) {
        ssize_t n = recv(s->fd, tmp, sizeof(tmp), 0);
        if (n > 0) {
          if (s->is_xml) {
            bb_push_bytes(&s->xml_rx, tmp, (size_t)n);
            flush_xml_messages(s);
          } else {
            emit_resp_sock_event(s->req_id, 0u, s->owner_obj_id, IO_SOCK_EV_DATA, tmp, (size_t)n);
          }
        } else if (n == 0) {
          uint32_t rid = s->req_id, oid = s->owner_obj_id; uint8_t x = s->is_xml;
          close_sock_slot(s);
          emit_resp_sock_event(rid, x, oid, IO_SOCK_EV_CLOSE, NULL, 0u);
          break;
        } else {
          if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            uint32_t rid = s->req_id, oid = s->owner_obj_id; uint8_t x = s->is_xml;
            close_sock_slot(s);
            emit_resp_sock_event(rid, x, oid, IO_SOCK_EV_ERROR, NULL, 0u);
          }
          break;
        }
      }
    }
  }
}

/* ---- Public CFIO API ---- */

bool cf_io_init(const char *base_dir, bool offline, bool headless) {
  memset(&g_io, 0, sizeof(g_io));
  for (uint32_t i = 0u; i < CF_MAX_SOCKETS; i++) g_io.sockets[i].fd = -1;
  g_io.offline = offline;
  g_io.headless = headless;
  if (base_dir && base_dir[0]) snprintf(g_io.base_dir, sizeof(g_io.base_dir), "%s", base_dir);
  init_lso_dir();
  g_io.inited = true;
  return true;
}

void cf_io_set_base_dir(const char *base_dir) {
  if (base_dir && base_dir[0]) snprintf(g_io.base_dir, sizeof(g_io.base_dir), "%s", base_dir);
  else g_io.base_dir[0] = '\0';
}

void cf_io_process_requests(const uint8_t *cfio_reqs, size_t len) {
  if (!g_io.inited) cf_io_init(NULL, false, false);
  if (!cfio_reqs || len < 10u) return;
  IoRd r = { cfio_reqs, len, 0u, true };
  uint32_t magic = io_rd_u32(&r);
  uint8_t ver = io_rd_u8(&r), dir = io_rd_u8(&r);
  uint32_t count = io_rd_u32(&r);
  if (!r.ok || magic != CFIO_MAGIC || ver != CFIO_VERSION || dir != CFIO_DIR_REQ) return;

  for (uint32_t idx = 0u; idx < count && r.ok && r.pos < r.len; idx++) {
    uint8_t k = io_rd_u8(&r);
    if (!r.ok) break;
    if (k == IO_REQ_HTTP) {
      uint32_t req_id = io_rd_u32(&r);
      uint8_t method = io_rd_u8(&r), owner_kind = io_rd_u8(&r);
      uint32_t owner_obj_id = io_rd_u32(&r);
      char *url = io_rd_str32_dup(&r, NULL);
      char *ctype = io_rd_str32_dup(&r, NULL);
      uint32_t blen = 0u;
      const uint8_t *body = io_rd_bytes32(&r, &blen);
      if (r.ok && url) handle_http_req(req_id, method, owner_kind, owner_obj_id, url, ctype ? ctype : "", body, blen);
      free(url); free(ctype);
    } else if (k == IO_REQ_SOCK_CONNECT) {
      uint32_t req_id = io_rd_u32(&r); uint8_t is_xml = io_rd_u8(&r);
      uint32_t oid = io_rd_u32(&r);
      char *host = io_rd_str32_dup(&r, NULL);
      uint16_t port = io_rd_u16(&r);
      if (r.ok && host) handle_sock_connect(req_id, is_xml, oid, host, port);
      free(host);
    } else if (k == IO_REQ_SOCK_SEND) {
      (void)io_rd_u32(&r); (void)io_rd_u8(&r);
      uint32_t oid = io_rd_u32(&r);
      uint32_t plen = 0u;
      const uint8_t *pay = io_rd_bytes32(&r, &plen);
      if (r.ok) handle_sock_send(oid, pay, plen);
    } else if (k == IO_REQ_SOCK_CLOSE) {
      uint32_t req_id = io_rd_u32(&r); uint8_t is_xml = io_rd_u8(&r);
      uint32_t oid = io_rd_u32(&r);
      if (r.ok) handle_sock_close(req_id, is_xml, oid);
    } else if (k == IO_REQ_LSO_LOAD) {
      uint32_t req_id = io_rd_u32(&r), oid = io_rd_u32(&r);
      char *name = io_rd_str32_dup(&r, NULL);
      char *lp = io_rd_str32_dup(&r, NULL);
      if (r.ok && name) {
        g_io.stats.lso_loads++;
        char path[1280]; build_lso_filepath(name, path, sizeof(path));
        uint8_t *data = NULL; size_t dlen = 0u;
        if (read_disk_file(path, &data, &dlen) && dlen > 0u) emit_resp_lso_data(req_id, oid, 1u, data, dlen);
        else emit_resp_lso_data(req_id, oid, 0u, NULL, 0u);
        free(data);
      }
      free(name); free(lp);
    } else if (k == IO_REQ_LSO_SAVE) {
      (void)io_rd_u32(&r);
      char *name = io_rd_str32_dup(&r, NULL);
      char *lp = io_rd_str32_dup(&r, NULL);
      uint32_t slen = 0u;
      const uint8_t *sol = io_rd_bytes32(&r, &slen);
      if (r.ok && name) {
        g_io.stats.lso_saves++;
        char path[1280]; build_lso_filepath(name, path, sizeof(path));
        FILE *f = fopen(path, "wb");
        if (f) { if (slen > 0u && sol) fwrite(sol, 1u, slen, f); fclose(f); }
      }
      free(name); free(lp);
    } else if (k == IO_REQ_EXT_CALL) {
      uint32_t req_id = io_rd_u32(&r);
      char *fn = io_rd_str32_dup(&r, NULL);
      char *aj = io_rd_str32_dup(&r, NULL);
      if (r.ok) {
        g_io.stats.ext_calls++;
        emit_resp_ext_result(req_id, 1u, "ok");
      }
      free(fn); free(aj);
    } else if (k == IO_REQ_NAV_URL) {
      char *url = io_rd_str32_dup(&r, NULL);
      char *win = io_rd_str32_dup(&r, NULL);
      if (r.ok) g_io.stats.nav_urls++;
      free(url); free(win);
    } else {
      break;
    }
  }
}

const uint8_t *cf_io_poll_responses(size_t *out_len) {
  if (!g_io.inited) { if (out_len) *out_len = 0u; return NULL; }
  drain_async_http_responses();
  poll_active_sockets();
  if (g_io.stage_count == 0u || g_io.stage_buf.len <= 10u) {
    if (out_len) *out_len = 0u;
    return NULL;
  }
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
  CfByteBuf tmp = g_io.out_buf;
  g_io.out_buf = g_io.stage_buf;
  g_io.stage_buf = tmp;
  bb_clear(&g_io.stage_buf);
  g_io.stage_count = 0u;
  if (out_len) *out_len = g_io.out_buf.len;
  return g_io.out_buf.data;
}

void cf_io_get_stats(CfIoStats *out) { if (out) *out = g_io.stats; }

void cf_io_reset_sockets(void) {
  for (uint32_t i = 0u; i < CF_MAX_SOCKETS; i++) {
    if (g_io.sockets[i].used) close_sock_slot(&g_io.sockets[i]);
  }
  g_io.stats.active_sockets = 0u;
  if (g_io.http_sync_ready) {
    pthread_mutex_lock(&g_io.http_mtx);
    g_io.http_gen++;
    CfHttpJob *jobs = g_io.job_head; g_io.job_head = NULL; g_io.job_tail = NULL;
    CfHttpDone *dones = g_io.done_head; g_io.done_head = NULL; g_io.done_tail = NULL;
    pthread_mutex_unlock(&g_io.http_mtx);
    while (jobs) { CfHttpJob *n = jobs->next; free_http_job(jobs); jobs = n; }
    while (dones) { CfHttpDone *n = dones->next; free_http_done(dones); dones = n; }
  }
  bb_clear(&g_io.stage_buf);
  g_io.stage_count = 0u;
}

void cf_io_shutdown(void) {
  cf_io_reset_sockets();
  if (g_io.http_pool_started && g_io.http_sync_ready) {
    pthread_mutex_lock(&g_io.http_mtx);
    g_io.http_stop = true;
    pthread_cond_broadcast(&g_io.http_cv);
    pthread_mutex_unlock(&g_io.http_mtx);
    for (uint32_t i = 0u; i < CF_HTTP_WORKERS; i++) {
      pthread_join(g_io.http_threads[i], NULL);
    }
    g_io.http_pool_started = false;
  }
  if (g_io.http_sync_ready) {
    pthread_mutex_lock(&g_io.http_mtx);
    http_cache_clear_locked();
    pthread_mutex_unlock(&g_io.http_mtx);
    pthread_cond_destroy(&g_io.http_cv);
    pthread_mutex_destroy(&g_io.http_mtx);
    g_io.http_sync_ready = false;
  }
  if (g_io.curl_ready) {
    curl_global_cleanup();
    g_io.curl_ready = false;
  }
  bb_free(&g_io.stage_buf);
  bb_free(&g_io.out_buf);
  g_io.inited = false;
}

/* ---- Telemetry & OS Utilities ---- */

static uint32_t t_u32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t t_u64(const uint8_t *p) { return (uint64_t)t_u32(p) | ((uint64_t)t_u32(p + 4) << 32); }
static float t_f32(const uint8_t *p) {
  uint32_t u = t_u32(p); float f = 0.0f; memcpy(&f, &u, sizeof(f)); return f;
}

bool cf_decode_telemetry(const uint8_t *buf, size_t len, CfTelemetry *out) {
  if (!buf || !out || len < 96u) return false;
  memset(out, 0, sizeof(*out));
  out->swf_version        = buf[0];
  out->is_avm2            = buf[1];
  out->playing            = buf[2];
  out->compression        = buf[3];
  out->cur_frame          = t_u32(buf + 4);
  out->total_frames       = t_u32(buf + 8);
  out->stage_w            = t_f32(buf + 12);
  out->stage_h            = t_f32(buf + 16);
  out->frame_rate         = t_f32(buf + 20);
  out->active_nodes       = t_u32(buf + 24);
  out->draw_calls         = t_u32(buf + 28);
  out->visible_tris       = t_u32(buf + 32);
  out->visible_curves     = t_u32(buf + 36);
  out->cached_shapes      = t_u32(buf + 40);
  out->cached_textures    = t_u32(buf + 44);
  out->lru_used_bytes     = t_u64(buf + 48);
  out->lru_peak_bytes     = t_u64(buf + 56);
  out->lru_evictions      = t_u32(buf + 64);
  out->swf_shapes_total   = t_u32(buf + 68);
  out->swf_bitmaps_total  = t_u32(buf + 72);
  out->swf_sprites_total  = t_u32(buf + 76);
  out->avm1_tag_count     = t_u32(buf + 80);
  out->avm2_abc_count     = t_u32(buf + 84);
  out->state_bytes_len    = t_u32(buf + 88);
  out->vm_mode            = buf[92];
  if (len >= 101u) {
    out->vm_trace_count   = t_u32(buf + 93);
    out->vm_ops_executed  = t_u32(buf + 97);
  }
  if (len >= 113u) {
    out->audio_active_channels = t_u32(buf + 101);
    out->filter_pass_count     = t_u32(buf + 105);
    out->stage3d_draw_calls    = t_u32(buf + 109);
  }
  if (len >= 121u) {
    out->child_swf_count       = t_u32(buf + 113);
    out->pending_io_count      = t_u32(buf + 117);
  }
  return true;
}

double cf_now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}

void cf_query_memory_mb(double *working_set_mb, double *private_mb) {
  double ws = 0.0;
#ifdef __APPLE__
  struct mach_task_basic_info info;
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &count) == KERN_SUCCESS) {
    ws = (double)info.resident_size / (1024.0 * 1024.0);
  }
#else
  FILE *f = fopen("/proc/self/statm", "r");
  if (f) {
    unsigned long size_p = 0, res_p = 0;
    if (fscanf(f, "%lu %lu", &size_p, &res_p) == 2) {
      long ps = sysconf(_SC_PAGESIZE);
      ws = (double)res_p * (double)(ps > 0 ? ps : 4096) / (1024.0 * 1024.0);
    }
    fclose(f);
  }
#endif
  if (working_set_mb) *working_set_mb = ws;
  if (private_mb) *private_mb = ws;
}
