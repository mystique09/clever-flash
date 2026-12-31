/*
 * CleverFlash Companion WebSocket <-> Raw TCP Bridge (tools/cf_tcp_bridge.c)
 *
 * Minimal, zero-dependency, allowlisted RFC 6455 WebSocket-to-TCP relay for
 * running raw-TCP Flash multiplayer clients (SmartFoxClient 1.x/Pro, SFS2X,
 * XMLSocket, flash.net.Socket) from CleverFlash Browser WASM.
 *
 * Security (Default-Deny SSRF Protection):
 *   Refuses to start without at least one `--target host:port` or
 *   `--allow host:port` rule. Any WebSocket connection targeting a host/port
 *   outside the explicit allowlist is rejected with HTTP 403 Forbidden.
 *
 * Wire Contract:
 *   1 WebSocket connection = 1 upstream TCP connection (`TCP_NODELAY = 1`).
 *   Binary/text WS frames are forwarded verbatim as raw TCP bytes; incoming
 *   TCP bytes are forwarded verbatim as RFC 6455 binary (0x82) frames.
 *   Clean Ping/Pong and Close/EOF propagation in both directions.
 *
 * Usage:
 *   cf_tcp_bridge --listen 127.0.0.1:9340 --target 127.0.0.1:9339
 *   cf_tcp_bridge --listen 127.0.0.1:9340 --allow 127.0.0.1:9339 --allow game.example:5588
 *
 * Build (Windows):
 *   clang -std=c11 -O3 -Wall -Wextra -Werror tools/cf_tcp_bridge.c -lws2_32 -o dist/cf_tcp_bridge.exe
 * Build (POSIX):
 *   cc -std=c11 -O3 -Wall -Wextra -Werror tools/cf_tcp_bridge.c -o dist/cf_tcp_bridge
 */

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET cf_sock_t;
#define CF_INVALID_SOCK INVALID_SOCKET
#define cf_close_sock(s) closesocket(s)
#define cf_sock_wouldblock() (WSAGetLastError() == WSAEWOULDBLOCK || WSAGetLastError() == WSAEINPROGRESS)
#else
#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
typedef int cf_sock_t;
#define CF_INVALID_SOCK (-1)
#define cf_close_sock(s) close(s)
#define cf_sock_wouldblock() (errno == EWOULDBLOCK || errno == EAGAIN || errno == EINPROGRESS)
#endif

#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_ALLOW_RULES      64
#define MAX_SESSIONS         64
#define MAX_HTTP_HDR_BYTES   16384u
#define MAX_WS_FRAME_BYTES   (16u * 1024u * 1024u)
#define MAX_TX_BUF_BYTES     (16u * 1024u * 1024u)

/* ---- Dynamic Byte Buffer ---- */

typedef struct {
  uint8_t *data;
  size_t   len;
  size_t   cap;
} ByteBuf;

static void bb_free(ByteBuf *b) {
  free(b->data);
  b->data = NULL;
  b->len = 0;
  b->cap = 0;
}

static bool bb_reserve(ByteBuf *b, size_t extra) {
  if (extra > SIZE_MAX - b->len) return false;
  size_t need = b->len + extra;
  if (need <= b->cap) return true;
  size_t ncap = b->cap ? b->cap : 512u;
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

static bool bb_push(ByteBuf *b, const void *src, size_t n) {
  if (n == 0u) return true;
  if (b->len + n > MAX_TX_BUF_BYTES) return false;
  if (!bb_reserve(b, n)) return false;
  memcpy(b->data + b->len, src, n);
  b->len += n;
  return true;
}

static void bb_consume(ByteBuf *b, size_t n) {
  if (n == 0u) return;
  if (n >= b->len) {
    b->len = 0u;
    return;
  }
  memmove(b->data, b->data + n, b->len - n);
  b->len -= n;
}

/* ---- Minimal RFC 3174 SHA-1 + RFC 4648 Base64 (for RFC 6455 handshake) ---- */

static uint32_t rol32(uint32_t v, unsigned n) {
  return (v << n) | (v >> (32u - n));
}

static void sha1_compute(const uint8_t *msg, size_t len, uint8_t digest[20]) {
  uint32_t h0 = 0x67452301u, h1 = 0xEFCDAB89u, h2 = 0x98BADCFEu,
           h3 = 0x10325476u, h4 = 0xC3D2E1F0u;
  size_t bit_len = len * 8u;
  size_t pad_len = ((len + 9u + 63u) / 64u) * 64u;
  uint8_t *buf = (uint8_t *)calloc(1u, pad_len);
  if (!buf) return;
  if (len > 0u) memcpy(buf, msg, len);
  buf[len] = 0x80u;
  for (int i = 0; i < 8; i++) {
    buf[pad_len - 1u - (size_t)i] = (uint8_t)((bit_len >> (i * 8)) & 0xFFu);
  }
  for (size_t off = 0u; off < pad_len; off += 64u) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) {
      w[i] = ((uint32_t)buf[off + (size_t)i * 4u] << 24) |
             ((uint32_t)buf[off + (size_t)i * 4u + 1u] << 16) |
             ((uint32_t)buf[off + (size_t)i * 4u + 2u] << 8) |
             ((uint32_t)buf[off + (size_t)i * 4u + 3u]);
    }
    for (int i = 16; i < 80; i++) {
      w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1u);
    }
    uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
    for (int i = 0; i < 80; i++) {
      uint32_t f, k;
      if (i < 20)      { f = (b & c) | ((~b) & d); k = 0x5A827999u; }
      else if (i < 40) { f = b ^ c ^ d;            k = 0x6ED9EBA1u; }
      else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
      else             { f = b ^ c ^ d;            k = 0xCA62C1D6u; }
      uint32_t tmp = rol32(a, 5u) + f + e + k + w[i];
      e = d; d = c; c = rol32(b, 30u); b = a; a = tmp;
    }
    h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
  }
  free(buf);
  uint32_t hs[5] = { h0, h1, h2, h3, h4 };
  for (int i = 0; i < 5; i++) {
    digest[i * 4 + 0] = (uint8_t)((hs[i] >> 24) & 0xFFu);
    digest[i * 4 + 1] = (uint8_t)((hs[i] >> 16) & 0xFFu);
    digest[i * 4 + 2] = (uint8_t)((hs[i] >> 8) & 0xFFu);
    digest[i * 4 + 3] = (uint8_t)(hs[i] & 0xFFu);
  }
}

static void base64_encode_20(const uint8_t in[20], char out[29]) {
  static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  int o = 0;
  for (int i = 0; i < 20; i += 3) {
    uint32_t v = ((uint32_t)in[i] << 16) |
                 ((i + 1 < 20) ? ((uint32_t)in[i + 1] << 8) : 0u) |
                 ((i + 2 < 20) ? (uint32_t)in[i + 2] : 0u);
    out[o++] = tbl[(v >> 18) & 63u];
    out[o++] = tbl[(v >> 12) & 63u];
    out[o++] = (i + 1 < 20) ? tbl[(v >> 6) & 63u] : '=';
    out[o++] = (i + 2 < 20) ? tbl[v & 63u] : '=';
  }
  out[o] = '\0';
}

/* ---- Allowlist & Host:Port Parsing ---- */

typedef struct {
  char     host[256];
  uint16_t port; /* 0 = wildcard port (`host:*`) */
} AllowRule;

static AllowRule g_allow[MAX_ALLOW_RULES];
static int       g_allow_count = 0;
static bool      g_has_default_target = false;
static char      g_default_host[256];
static uint16_t  g_default_port = 0u;
static bool      g_verbose = false;

static int str_eq_ci(const char *a, const char *b) {
  while (*a && *b) {
    if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
    a++; b++;
  }
  return (*a == '\0' && *b == '\0');
}

static bool parse_host_port(const char *spec, char *out_host, size_t host_cap, uint16_t *out_port, bool allow_wild_port) {
  if (!spec || !spec[0]) return false;
  const char *colon = NULL;
  if (spec[0] == '[') {
    const char *rb = strchr(spec, ']');
    if (!rb || rb[1] != ':') return false;
    size_t hlen = (size_t)(rb - (spec + 1));
    if (hlen == 0u || hlen >= host_cap) return false;
    memcpy(out_host, spec + 1, hlen);
    out_host[hlen] = '\0';
    colon = rb + 1;
  } else {
    colon = strrchr(spec, ':');
    if (!colon) return false;
    size_t hlen = (size_t)(colon - spec);
    if (hlen == 0u || hlen >= host_cap) return false;
    memcpy(out_host, spec, hlen);
    out_host[hlen] = '\0';
  }
  const char *ps = colon + 1;
  if (allow_wild_port && strcmp(ps, "*") == 0) {
    *out_port = 0u;
    return true;
  }
  char *endp = NULL;
  unsigned long p = strtoul(ps, &endp, 10);
  if (!endp || *endp != '\0' || p == 0ul || p > 65535ul) return false;
  *out_port = (uint16_t)p;
  return true;
}

static bool add_allow_rule(const char *host, uint16_t port) {
  if (g_allow_count >= MAX_ALLOW_RULES) return false;
  snprintf(g_allow[g_allow_count].host, sizeof(g_allow[g_allow_count].host), "%s", host);
  g_allow[g_allow_count].port = port;
  g_allow_count++;
  return true;
}

static bool host_matches_rule(const char *rule_host, const char *req_host) {
  if (!rule_host || !req_host || !rule_host[0] || !req_host[0]) return false;
  if (rule_host[0] == '*' && rule_host[1] == '.' && rule_host[2] != '\0') {
    const char *suffix = rule_host + 1; /* ".example.com" */
    size_t slen = strlen(suffix);
    size_t rlen = strlen(req_host);
    if (rlen <= slen) return false;
    return str_eq_ci(req_host + (rlen - slen), suffix) != 0;
  }
  return str_eq_ci(rule_host, req_host) != 0;
}

static bool is_target_allowed(const char *host, uint16_t port) {
  if (!host || !host[0] || port == 0u) return false;
  for (int i = 0; i < g_allow_count; i++) {
    bool host_ok = host_matches_rule(g_allow[i].host, host);
    bool port_ok = (g_allow[i].port == 0u) || (g_allow[i].port == port);
    if (host_ok && port_ok) return true;
  }
  return false;
}

static int hex_val(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static void url_decode_into(const char *src, size_t slen, char *dst, size_t dcap) {
  size_t o = 0u;
  for (size_t i = 0u; i < slen && o + 1u < dcap; i++) {
    if (src[i] == '%' && i + 2u < slen) {
      int hi = hex_val(src[i + 1u]), lo = hex_val(src[i + 2u]);
      if (hi >= 0 && lo >= 0) {
        dst[o++] = (char)((hi << 4) | lo);
        i += 2u;
        continue;
      }
    }
    dst[o++] = (src[i] == '+') ? ' ' : src[i];
  }
  dst[o] = '\0';
}

/* ---- Socket Utilities ---- */

static void set_nonblock_and_nodelay(cf_sock_t s) {
#ifdef _WIN32
  u_long nb = 1u;
  ioctlsocket(s, (long)FIONBIO, &nb);
#else
  int fl = fcntl(s, F_GETFL, 0);
  if (fl >= 0) fcntl(s, F_SETFL, fl | O_NONBLOCK);
#endif
  int one = 1;
  setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, (int)sizeof(one));
}

static cf_sock_t dial_tcp_nonblock(const char *host, uint16_t port, bool *out_connected) {
  *out_connected = false;
  char port_s[16];
  snprintf(port_s, sizeof(port_s), "%u", (unsigned)port);
  struct addrinfo hints;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_protocol = IPPROTO_TCP;
  struct addrinfo *res = NULL;
  if (getaddrinfo(host, port_s, &hints, &res) != 0 || !res) return CF_INVALID_SOCK;

  cf_sock_t s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (s == CF_INVALID_SOCK) {
    freeaddrinfo(res);
    return CF_INVALID_SOCK;
  }
  set_nonblock_and_nodelay(s);
  int rc = connect(s, res->ai_addr, (int)res->ai_addrlen);
  freeaddrinfo(res);
  if (rc == 0) {
    *out_connected = true;
    return s;
  }
  if (cf_sock_wouldblock()) {
    return s;
  }
  cf_close_sock(s);
  return CF_INVALID_SOCK;
}

/* ---- Bridged Session State ---- */

typedef enum {
  SESS_HANDSHAKE = 0,
  SESS_OPEN      = 1,
  SESS_DRAIN_CLOSE = 2
} SessState;

typedef struct {
  bool      used;
  SessState state;
  cf_sock_t ws_sock;
  cf_sock_t tcp_sock;
  bool      tcp_connecting;
  bool      tcp_connected;
  char      target_host[256];
  uint16_t  target_port;
  ByteBuf   ws_rx;
  ByteBuf   ws_tx;
  ByteBuf   tcp_tx;
} BridgeSession;

static BridgeSession g_sess[MAX_SESSIONS];

static void close_session(BridgeSession *s) {
  if (!s || !s->used) return;
  if (g_verbose && s->target_host[0]) {
    fprintf(stderr, "[cf_tcp_bridge] closed %s:%u\n", s->target_host, (unsigned)s->target_port);
  }
  if (s->ws_sock != CF_INVALID_SOCK) cf_close_sock(s->ws_sock);
  if (s->tcp_sock != CF_INVALID_SOCK) cf_close_sock(s->tcp_sock);
  bb_free(&s->ws_rx);
  bb_free(&s->ws_tx);
  bb_free(&s->tcp_tx);
  memset(s, 0, sizeof(*s));
  s->ws_sock = CF_INVALID_SOCK;
  s->tcp_sock = CF_INVALID_SOCK;
}

static bool ws_queue_frame(ByteBuf *dst, uint8_t opcode, const uint8_t *payload, size_t len) {
  uint8_t hdr[10];
  size_t hlen = 0u;
  hdr[0] = (uint8_t)(0x80u | (opcode & 0x0Fu));
  if (len < 126u) {
    hdr[1] = (uint8_t)len;
    hlen = 2u;
  } else if (len <= 65535u) {
    hdr[1] = 126u;
    hdr[2] = (uint8_t)((len >> 8) & 0xFFu);
    hdr[3] = (uint8_t)(len & 0xFFu);
    hlen = 4u;
  } else {
    hdr[1] = 127u;
    uint64_t l64 = (uint64_t)len;
    for (int i = 0; i < 8; i++) {
      hdr[2 + i] = (uint8_t)((l64 >> (56 - i * 8)) & 0xFFu);
    }
    hlen = 10u;
  }
  if (!bb_push(dst, hdr, hlen)) return false;
  if (len > 0u && payload) return bb_push(dst, payload, len);
  return true;
}

static void ws_send_http_error(BridgeSession *s, const char *status, const char *body) {
  char resp[512];
  int n = snprintf(resp, sizeof(resp),
                   "HTTP/1.1 %s\r\n"
                   "Content-Type: text/plain\r\n"
                   "Content-Length: %u\r\n"
                   "Connection: close\r\n\r\n%s",
                   status, (unsigned)strlen(body), body);
  if (n > 0) bb_push(&s->ws_tx, resp, (size_t)n);
  s->state = SESS_DRAIN_CLOSE;
}

static void handle_ws_handshake(BridgeSession *s) {
  /* Locate end of HTTP request header ("\r\n\r\n") */
  size_t hdr_end = 0u;
  for (size_t i = 0u; i + 3u < s->ws_rx.len; i++) {
    if (s->ws_rx.data[i] == '\r' && s->ws_rx.data[i + 1u] == '\n' &&
        s->ws_rx.data[i + 2u] == '\r' && s->ws_rx.data[i + 3u] == '\n') {
      hdr_end = i + 4u;
      break;
    }
  }
  if (hdr_end == 0u) {
    if (s->ws_rx.len > MAX_HTTP_HDR_BYTES) {
      ws_send_http_error(s, "400 Bad Request", "Header too large\n");
    }
    return;
  }

  char *hdr = (char *)malloc(hdr_end + 1u);
  if (!hdr) { close_session(s); return; }
  memcpy(hdr, s->ws_rx.data, hdr_end);
  hdr[hdr_end] = '\0';
  bb_consume(&s->ws_rx, hdr_end);

  /* Parse request line: GET <path[?query]> HTTP/1.1 */
  char *line_end = strstr(hdr, "\r\n");
  if (!line_end || strncmp(hdr, "GET ", 4u) != 0) {
    free(hdr);
    ws_send_http_error(s, "400 Bad Request", "Expected GET WebSocket upgrade\n");
    return;
  }
  char *path_start = hdr + 4;
  char *path_end = strchr(path_start, ' ');
  if (!path_end || path_end > line_end) {
    free(hdr);
    ws_send_http_error(s, "400 Bad Request", "Malformed request line\n");
    return;
  }

  /* Extract optional ?host=...&port=... query parameters */
  char q_host[256]; q_host[0] = '\0';
  uint16_t q_port = 0u;
  char *qmark = (char *)memchr(path_start, '?', (size_t)(path_end - path_start));
  if (qmark) {
    char *qp = qmark + 1;
    while (qp < path_end) {
      char *amp = (char *)memchr(qp, '&', (size_t)(path_end - qp));
      char *seg_end = amp ? amp : path_end;
      char *eq = (char *)memchr(qp, '=', (size_t)(seg_end - qp));
      if (eq) {
        size_t klen = (size_t)(eq - qp);
        const char *vs = eq + 1;
        size_t vlen = (size_t)(seg_end - vs);
        if (klen == 4u && strncmp(qp, "host", 4u) == 0) {
          url_decode_into(vs, vlen, q_host, sizeof(q_host));
        } else if (klen == 4u && strncmp(qp, "port", 4u) == 0) {
          char pbuf[16];
          url_decode_into(vs, vlen, pbuf, sizeof(pbuf));
          unsigned long pv = strtoul(pbuf, NULL, 10);
          if (pv > 0ul && pv <= 65535ul) q_port = (uint16_t)pv;
        }
      }
      qp = amp ? (amp + 1) : path_end;
    }
  }

  /* Extract Sec-WebSocket-Key header (case-insensitive) */
  char ws_key[128]; ws_key[0] = '\0';
  char *cur = line_end + 2;
  while (cur < hdr + hdr_end) {
    char *nl = strstr(cur, "\r\n");
    if (!nl || nl == cur) break;
    char *colon = (char *)memchr(cur, ':', (size_t)(nl - cur));
    if (colon) {
      size_t nlen = (size_t)(colon - cur);
      if (nlen == 17u) {
        char kname[18];
        memcpy(kname, cur, 17u);
        kname[17] = '\0';
        if (str_eq_ci(kname, "Sec-WebSocket-Key")) {
          const char *vs = colon + 1;
          while (vs < nl && (*vs == ' ' || *vs == '\t')) vs++;
          const char *ve = nl;
          while (ve > vs && (ve[-1] == ' ' || ve[-1] == '\t')) ve--;
          size_t vlen = (size_t)(ve - vs);
          if (vlen > 0u && vlen < sizeof(ws_key)) {
            memcpy(ws_key, vs, vlen);
            ws_key[vlen] = '\0';
          }
        }
      }
    }
    cur = nl + 2;
  }
  free(hdr);

  if (!ws_key[0]) {
    ws_send_http_error(s, "400 Bad Request", "Missing Sec-WebSocket-Key\n");
    return;
  }

  /* Resolve target & enforce explicit allowlist */
  if (q_host[0] && q_port > 0u) {
    snprintf(s->target_host, sizeof(s->target_host), "%s", q_host);
    s->target_port = q_port;
  } else if (g_has_default_target) {
    snprintf(s->target_host, sizeof(s->target_host), "%s", g_default_host);
    s->target_port = g_default_port;
  } else {
    ws_send_http_error(s, "400 Bad Request", "Missing ?host=...&port=... and no default --target configured\n");
    return;
  }

  if (!is_target_allowed(s->target_host, s->target_port)) {
    fprintf(stderr, "[cf_tcp_bridge] REJECTED disallowed target %s:%u\n",
            s->target_host, (unsigned)s->target_port);
    ws_send_http_error(s, "403 Forbidden", "Target host:port is not in --allow list\n");
    return;
  }

  /* Dial upstream TCP server */
  bool imm_connected = false;
  cf_sock_t tcp = dial_tcp_nonblock(s->target_host, s->target_port, &imm_connected);
  if (tcp == CF_INVALID_SOCK) {
    fprintf(stderr, "[cf_tcp_bridge] upstream TCP dial failed for %s:%u\n",
            s->target_host, (unsigned)s->target_port);
    ws_send_http_error(s, "502 Bad Gateway", "Upstream TCP connect failed\n");
    return;
  }

  /* Compute Sec-WebSocket-Accept & queue 101 Switching Protocols */
  static const char WS_GUID[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
  char concat[200];
  int clen = snprintf(concat, sizeof(concat), "%s%s", ws_key, WS_GUID);
  uint8_t digest[20];
  sha1_compute((const uint8_t *)concat, (size_t)clen, digest);
  char accept_b64[29];
  base64_encode_20(digest, accept_b64);

  char upgrade_resp[256];
  int ulen = snprintf(upgrade_resp, sizeof(upgrade_resp),
                      "HTTP/1.1 101 Switching Protocols\r\n"
                      "Upgrade: websocket\r\n"
                      "Connection: Upgrade\r\n"
                      "Sec-WebSocket-Accept: %s\r\n\r\n",
                      accept_b64);
  if (!bb_push(&s->ws_tx, upgrade_resp, (size_t)ulen)) {
    cf_close_sock(tcp);
    close_session(s);
    return;
  }

  s->tcp_sock = tcp;
  s->tcp_connected = imm_connected;
  s->tcp_connecting = !imm_connected;
  s->state = SESS_OPEN;
  if (g_verbose) {
    fprintf(stderr, "[cf_tcp_bridge] bridged -> %s:%u (%s)\n",
            s->target_host, (unsigned)s->target_port,
            imm_connected ? "connected" : "connecting");
  }
}

static bool process_ws_frames(BridgeSession *s) {
  while (s->ws_rx.len >= 2u) {
    const uint8_t *p = s->ws_rx.data;
    uint8_t b0 = p[0];
    uint8_t b1 = p[1];
    uint8_t opcode = b0 & 0x0Fu;
    bool masked = (b1 & 0x80u) != 0u;
    uint64_t plen = (uint64_t)(b1 & 0x7Fu);
    size_t off = 2u;

    if (plen == 126u) {
      if (s->ws_rx.len < off + 2u) return true;
      plen = ((uint64_t)p[off] << 8) | (uint64_t)p[off + 1u];
      off += 2u;
    } else if (plen == 127u) {
      if (s->ws_rx.len < off + 8u) return true;
      plen = 0u;
      for (int i = 0; i < 8; i++) plen = (plen << 8) | (uint64_t)p[off + (size_t)i];
      off += 8u;
    }
    if (plen > MAX_WS_FRAME_BYTES) return false;

    uint8_t mask_key[4] = { 0, 0, 0, 0 };
    if (masked) {
      if (s->ws_rx.len < off + 4u) return true;
      memcpy(mask_key, p + off, 4u);
      off += 4u;
    }
    if (s->ws_rx.len < off + (size_t)plen) return true;

    size_t pay_len = (size_t)plen;
    uint8_t *unmasked = NULL;
    if (pay_len > 0u) {
      unmasked = (uint8_t *)malloc(pay_len);
      if (!unmasked) return false;
      memcpy(unmasked, p + off, pay_len);
      if (masked) {
        for (size_t i = 0u; i < pay_len; i++) unmasked[i] ^= mask_key[i & 3u];
      }
    }
    bb_consume(&s->ws_rx, off + pay_len);

    if (opcode == 0x0u || opcode == 0x1u || opcode == 0x2u) {
      /* Continuation / Text / Binary -> forward verbatim as raw TCP bytes */
      if (pay_len > 0u) {
        bool ok = bb_push(&s->tcp_tx, unmasked, pay_len);
        free(unmasked);
        if (!ok) return false;
      }
    } else if (opcode == 0x9u) {
      /* Ping -> reply with Pong echoing exact payload */
      bool ok = ws_queue_frame(&s->ws_tx, 0xAu, unmasked, pay_len);
      free(unmasked);
      if (!ok) return false;
    } else if (opcode == 0xAu) {
      /* Pong -> ignore */
      free(unmasked);
    } else if (opcode == 0x8u) {
      /* Close -> echo Close frame and drain-close */
      uint8_t close_code[2] = { 0x03u, 0xE8u };
      ws_queue_frame(&s->ws_tx, 0x8u, pay_len >= 2u ? unmasked : close_code, pay_len >= 2u ? 2u : 2u);
      free(unmasked);
      if (s->tcp_sock != CF_INVALID_SOCK) {
        cf_close_sock(s->tcp_sock);
        s->tcp_sock = CF_INVALID_SOCK;
        s->tcp_connected = false;
        s->tcp_connecting = false;
      }
      s->state = SESS_DRAIN_CLOSE;
      return true;
    } else {
      free(unmasked);
      return false;
    }
  }
  return true;
}

static bool drain_buf_to_sock(cf_sock_t sock, ByteBuf *buf) {
  while (buf->len > 0u) {
    int chunk = buf->len > 65536u ? 65536 : (int)buf->len;
    int n = send(sock, (const char *)buf->data, chunk, 0);
    if (n > 0) {
      bb_consume(buf, (size_t)n);
    } else if (cf_sock_wouldblock()) {
      return true;
    } else {
      return false;
    }
  }
  return true;
}

static void print_usage(const char *prog) {
  fprintf(stderr,
          "CleverFlash Allowlisted WebSocket <-> TCP Bridge\n"
          "Usage:\n"
          "  %s [--listen host:port] (--target host:port | --allow host:port) [--allow ...] [--verbose]\n\n"
          "Options:\n"
          "  --listen host:port   Listen address (default: 127.0.0.1:9340)\n"
          "  --target host:port   Default upstream TCP target (automatically allowlisted)\n"
          "  --allow  host:port   Allowlisted upstream target (`host:*` or `*.domain.com:port`)\n"
          "  --verbose            Log connections and closures\n",
          prog);
}

int main(int argc, char **argv) {
  char listen_host[256] = "127.0.0.1";
  uint16_t listen_port = 9340u;

  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--listen") == 0 && i + 1 < argc) {
      if (!parse_host_port(argv[++i], listen_host, sizeof(listen_host), &listen_port, false)) {
        fprintf(stderr, "Invalid --listen value (expected host:port)\n");
        return 2;
      }
    } else if (strcmp(argv[i], "--target") == 0 && i + 1 < argc) {
      if (!parse_host_port(argv[++i], g_default_host, sizeof(g_default_host), &g_default_port, false)) {
        fprintf(stderr, "Invalid --target value (expected host:port)\n");
        return 2;
      }
      g_has_default_target = true;
      add_allow_rule(g_default_host, g_default_port);
    } else if (strcmp(argv[i], "--allow") == 0 && i + 1 < argc) {
      char ah[256]; uint16_t ap = 0u;
      if (!parse_host_port(argv[++i], ah, sizeof(ah), &ap, true)) {
        fprintf(stderr, "Invalid --allow value (expected host:port or host:*)\n");
        return 2;
      }
      if (!add_allow_rule(ah, ap)) {
        fprintf(stderr, "Too many --allow rules (max %d)\n", MAX_ALLOW_RULES);
        return 2;
      }
    } else if (strcmp(argv[i], "--verbose") == 0 || strcmp(argv[i], "-v") == 0) {
      g_verbose = true;
    } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
      print_usage(argv[0]);
      return 0;
    } else {
      fprintf(stderr, "Unknown option: %s\n", argv[i]);
      print_usage(argv[0]);
      return 2;
    }
  }

  if (g_allow_count == 0) {
    fprintf(stderr, "Error: refusing to run as an open proxy. Specify at least one --target or --allow rule.\n\n");
    print_usage(argv[0]);
    return 2;
  }

#ifdef _WIN32
  WSADATA wd;
  if (WSAStartup(MAKEWORD(2, 2), &wd) != 0) {
    fprintf(stderr, "WSAStartup failed\n");
    return 1;
  }
#else
  signal(SIGPIPE, SIG_IGN);
#endif

  for (int i = 0; i < MAX_SESSIONS; i++) {
    g_sess[i].ws_sock = CF_INVALID_SOCK;
    g_sess[i].tcp_sock = CF_INVALID_SOCK;
  }

  char lport_s[16];
  snprintf(lport_s, sizeof(lport_s), "%u", (unsigned)listen_port);
  struct addrinfo hints, *lres = NULL;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = AI_PASSIVE;
  if (getaddrinfo(listen_host, lport_s, &hints, &lres) != 0 || !lres) {
    fprintf(stderr, "Failed to resolve listen address %s:%u\n", listen_host, (unsigned)listen_port);
    return 1;
  }

  cf_sock_t listen_sock = socket(lres->ai_family, lres->ai_socktype, lres->ai_protocol);
  if (listen_sock == CF_INVALID_SOCK) {
    freeaddrinfo(lres);
    fprintf(stderr, "socket() failed\n");
    return 1;
  }
  int reuse = 1;
  setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, (const char *)&reuse, (int)sizeof(reuse));
  if (bind(listen_sock, lres->ai_addr, (int)lres->ai_addrlen) != 0 || listen(listen_sock, 32) != 0) {
    freeaddrinfo(lres);
    cf_close_sock(listen_sock);
    fprintf(stderr, "Failed to bind/listen on %s:%u\n", listen_host, (unsigned)listen_port);
    return 1;
  }
  freeaddrinfo(lres);
  set_nonblock_and_nodelay(listen_sock);

  printf("cf_tcp_bridge listening on ws://%s:%u (%d allow rule%s",
         listen_host, (unsigned)listen_port, g_allow_count, g_allow_count == 1 ? "" : "s");
  if (g_has_default_target) {
    printf(", default target %s:%u", g_default_host, (unsigned)g_default_port);
  }
  printf(")\n");
  fflush(stdout);

  uint8_t tmp[16384];
  for (;;) {
    fd_set rfds, wfds, efds;
    FD_ZERO(&rfds);
    FD_ZERO(&wfds);
    FD_ZERO(&efds);

    FD_SET(listen_sock, &rfds);
    int max_fd = (int)listen_sock;

    for (int i = 0; i < MAX_SESSIONS; i++) {
      BridgeSession *s = &g_sess[i];
      if (!s->used) continue;
      if (s->ws_sock != CF_INVALID_SOCK) {
        if (s->state != SESS_DRAIN_CLOSE) FD_SET(s->ws_sock, &rfds);
        if (s->ws_tx.len > 0u) FD_SET(s->ws_sock, &wfds);
        if ((int)s->ws_sock > max_fd) max_fd = (int)s->ws_sock;
      }
      if (s->tcp_sock != CF_INVALID_SOCK) {
        if (s->tcp_connecting) {
          FD_SET(s->tcp_sock, &wfds);
          FD_SET(s->tcp_sock, &efds);
        } else if (s->tcp_connected) {
          FD_SET(s->tcp_sock, &rfds);
          if (s->tcp_tx.len > 0u) FD_SET(s->tcp_sock, &wfds);
        }
        if ((int)s->tcp_sock > max_fd) max_fd = (int)s->tcp_sock;
      }
    }

    struct timeval tv = { 0, 50000 }; /* 50ms tick */
    int ready = select(max_fd + 1, &rfds, &wfds, &efds, &tv);
    if (ready < 0) {
#ifndef _WIN32
      if (errno == EINTR) continue;
#endif
      break;
    }
    if (ready == 0) continue;

    /* Accept incoming browser WebSocket connections */
    if (FD_ISSET(listen_sock, &rfds)) {
      for (;;) {
        cf_sock_t cs = accept(listen_sock, NULL, NULL);
        if (cs == CF_INVALID_SOCK) break;
        set_nonblock_and_nodelay(cs);
        BridgeSession *slot = NULL;
        for (int i = 0; i < MAX_SESSIONS; i++) {
          if (!g_sess[i].used) { slot = &g_sess[i]; break; }
        }
        if (!slot) {
          cf_close_sock(cs);
          continue;
        }
        memset(slot, 0, sizeof(*slot));
        slot->used = true;
        slot->state = SESS_HANDSHAKE;
        slot->ws_sock = cs;
        slot->tcp_sock = CF_INVALID_SOCK;
      }
    }

    /* Drive active bridged sessions */
    for (int i = 0; i < MAX_SESSIONS; i++) {
      BridgeSession *s = &g_sess[i];
      if (!s->used) continue;

      /* 1. Drain outbound WS bytes */
      if (s->ws_sock != CF_INVALID_SOCK && s->ws_tx.len > 0u && FD_ISSET(s->ws_sock, &wfds)) {
        if (!drain_buf_to_sock(s->ws_sock, &s->ws_tx)) {
          close_session(s);
          continue;
        }
        if (s->state == SESS_DRAIN_CLOSE && s->ws_tx.len == 0u) {
          close_session(s);
          continue;
        }
      }

      /* 2. Handle incoming WS bytes */
      if (s->ws_sock != CF_INVALID_SOCK && s->state != SESS_DRAIN_CLOSE && FD_ISSET(s->ws_sock, &rfds)) {
        int n = recv(s->ws_sock, (char *)tmp, (int)sizeof(tmp), 0);
        if (n > 0) {
          if (!bb_push(&s->ws_rx, tmp, (size_t)n)) {
            close_session(s);
            continue;
          }
          if (s->state == SESS_HANDSHAKE) {
            handle_ws_handshake(s);
            if (s->used && s->state == SESS_OPEN && s->ws_rx.len > 0u) {
              if (!process_ws_frames(s)) { close_session(s); continue; }
            }
          } else if (s->state == SESS_OPEN) {
            if (!process_ws_frames(s)) { close_session(s); continue; }
          }
          /* Opportunistically flush newly queued WS/TCP writes immediately */
          if (s->used && s->ws_tx.len > 0u) {
            if (!drain_buf_to_sock(s->ws_sock, &s->ws_tx)) { close_session(s); continue; }
            if (s->state == SESS_DRAIN_CLOSE && s->ws_tx.len == 0u) { close_session(s); continue; }
          }
          if (s->used && s->tcp_connected && s->tcp_tx.len > 0u) {
            if (!drain_buf_to_sock(s->tcp_sock, &s->tcp_tx)) {
              uint8_t cc[2] = { 0x03u, 0xF3u };
              ws_queue_frame(&s->ws_tx, 0x8u, cc, 2u);
              s->state = SESS_DRAIN_CLOSE;
              continue;
            }
          }
        } else if (n == 0 || !cf_sock_wouldblock()) {
          close_session(s);
          continue;
        }
      }

      if (!s->used || s->tcp_sock == CF_INVALID_SOCK) continue;

      /* 3. Complete non-blocking upstream TCP connect */
      if (s->tcp_connecting) {
        bool failed = FD_ISSET(s->tcp_sock, &efds) != 0;
        if (!failed && FD_ISSET(s->tcp_sock, &wfds)) {
          int so_err = 0;
          socklen_t slen = (socklen_t)sizeof(so_err);
          if (getsockopt(s->tcp_sock, SOL_SOCKET, SO_ERROR, (char *)&so_err, &slen) == 0 && so_err == 0) {
            s->tcp_connecting = false;
            s->tcp_connected = true;
            if (g_verbose) {
              fprintf(stderr, "[cf_tcp_bridge] upstream connected %s:%u\n",
                      s->target_host, (unsigned)s->target_port);
            }
            if (s->tcp_tx.len > 0u && !drain_buf_to_sock(s->tcp_sock, &s->tcp_tx)) {
              failed = true;
            }
          } else {
            failed = true;
          }
        }
        if (failed) {
          cf_close_sock(s->tcp_sock);
          s->tcp_sock = CF_INVALID_SOCK;
          s->tcp_connecting = false;
          uint8_t cc[2] = { 0x03u, 0xF3u }; /* 1011 Unexpected Condition */
          ws_queue_frame(&s->ws_tx, 0x8u, cc, 2u);
          s->state = SESS_DRAIN_CLOSE;
          continue;
        }
      }

      /* 4. Drain outbound TCP bytes */
      if (s->tcp_connected && s->tcp_tx.len > 0u && FD_ISSET(s->tcp_sock, &wfds)) {
        if (!drain_buf_to_sock(s->tcp_sock, &s->tcp_tx)) {
          cf_close_sock(s->tcp_sock);
          s->tcp_sock = CF_INVALID_SOCK;
          s->tcp_connected = false;
          uint8_t cc[2] = { 0x03u, 0xF3u };
          ws_queue_frame(&s->ws_tx, 0x8u, cc, 2u);
          s->state = SESS_DRAIN_CLOSE;
          continue;
        }
      }

      /* 5. Read incoming raw TCP bytes -> forward as RFC 6455 binary (0x82) WS frames */
      if (s->tcp_connected && FD_ISSET(s->tcp_sock, &rfds)) {
        int n = recv(s->tcp_sock, (char *)tmp, (int)sizeof(tmp), 0);
        if (n > 0) {
          if (!ws_queue_frame(&s->ws_tx, 0x2u, tmp, (size_t)n)) {
            close_session(s);
            continue;
          }
          if (!drain_buf_to_sock(s->ws_sock, &s->ws_tx)) {
            close_session(s);
            continue;
          }
        } else if (n == 0) {
          /* Upstream TCP EOF -> send Normal Closure (1000) to WS client */
          cf_close_sock(s->tcp_sock);
          s->tcp_sock = CF_INVALID_SOCK;
          s->tcp_connected = false;
          uint8_t cc[2] = { 0x03u, 0xE8u };
          ws_queue_frame(&s->ws_tx, 0x8u, cc, 2u);
          s->state = SESS_DRAIN_CLOSE;
          if (!drain_buf_to_sock(s->ws_sock, &s->ws_tx) || s->ws_tx.len == 0u) {
            close_session(s);
          }
        } else if (!cf_sock_wouldblock()) {
          cf_close_sock(s->tcp_sock);
          s->tcp_sock = CF_INVALID_SOCK;
          s->tcp_connected = false;
          uint8_t cc[2] = { 0x03u, 0xF3u };
          ws_queue_frame(&s->ws_tx, 0x8u, cc, 2u);
          s->state = SESS_DRAIN_CLOSE;
          if (!drain_buf_to_sock(s->ws_sock, &s->ws_tx) || s->ws_tx.len == 0u) {
            close_session(s);
          }
        }
      }
    }
  }

  for (int i = 0; i < MAX_SESSIONS; i++) close_session(&g_sess[i]);
  cf_close_sock(listen_sock);
#ifdef _WIN32
  WSACleanup();
#endif
  return 0;
}
