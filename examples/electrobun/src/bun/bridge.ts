import { existsSync } from "node:fs";
import { extname, join, normalize } from "node:path";
import type { ServerWebSocket } from "bun";
import {
  isTcpTargetAllowed,
  type AppConfig,
  type ClientConfigPayload,
} from "./config.ts";

type TcpConnState =
  | { readonly kind: "connecting"; readonly pending: Uint8Array[] }
  | {
      readonly kind: "open";
      readonly socket: Bun.Socket<undefined>;
      readonly writeQueue: Uint8Array[];
    }
  | { readonly kind: "closed" };

interface WsBridgeData {
  readonly targetHost: string;
  readonly targetPort: number;
  state: TcpConnState;
}

export interface LocalBridgeOptions {
  readonly config: AppConfig;
  readonly viewsDir: string;
  readonly runtimeDir: string;
  readonly port?: number;
}

export interface LocalBridgeHandle {
  readonly port: number;
  readonly baseUrl: string;
  readonly wsProxyUrl: string;
  readonly stop: () => void;
}

const MIME_TYPES: Readonly<Record<string, string>> = {
  ".html": "text/html; charset=utf-8",
  ".js": "text/javascript; charset=utf-8",
  ".mjs": "text/javascript; charset=utf-8",
  ".css": "text/css; charset=utf-8",
  ".json": "application/json; charset=utf-8",
  ".wasm": "application/wasm",
  ".png": "image/png",
  ".svg": "image/svg+xml",
  ".ico": "image/x-icon",
};

function safeJoinUnder(rootDir: string, relPath: string): string | null {
  const cleaned = normalize(relPath).replace(/^(\.\.[/\\])+/, "");
  if (cleaned.includes("..")) return null;
  const full = join(rootDir, cleaned);
  if (!full.startsWith(rootDir)) return null;
  return full;
}

function serveStaticFile(rootDir: string, relPath: string): Response {
  const full = safeJoinUnder(rootDir, relPath);
  if (!full || !existsSync(full)) {
    return new Response("Not Found", { status: 404 });
  }
  const ext = extname(full).toLowerCase();
  const contentType = MIME_TYPES[ext] ?? "application/octet-stream";
  return new Response(Bun.file(full), {
    headers: {
      "Content-Type": contentType,
      "Cache-Control": "no-store",
    },
  });
}

function flushTcpWriteQueue(
  socket: Bun.Socket<undefined>,
  queue: Uint8Array[]
): void {
  while (queue.length > 0) {
    const head = queue[0];
    if (!head) {
      queue.shift();
      continue;
    }
    const written = socket.write(head);
    if (written >= head.byteLength) {
      queue.shift();
    } else if (written > 0) {
      queue[0] = head.subarray(written);
      return;
    } else {
      return;
    }
  }
}

class MemoryCookieJar {
  private readonly domains = new Map<string, Map<string, string>>();

  store(url: URL, headers: Headers): void {
    const setCookies =
      typeof headers.getSetCookie === "function" ? headers.getSetCookie() : [];
    if (setCookies.length === 0) return;

    for (const raw of setCookies) {
      const parts = raw.split(";").map((p) => p.trim());
      const firstPart = parts[0] ?? "";
      const eq = firstPart.indexOf("=");
      if (eq <= 0) continue;
      const name = firstPart.slice(0, eq).trim();
      const val = firstPart.slice(eq + 1).trim();
      if (!name) continue;

      let domainKey = url.hostname.toLowerCase();
      for (let i = 1; i < parts.length; i++) {
        const attr = parts[i] ?? "";
        if (attr.toLowerCase().startsWith("domain=")) {
          const dom = attr.slice(7).trim().toLowerCase().replace(/^\./, "");
          if (dom && (domainKey === dom || domainKey.endsWith(`.${dom}`))) {
            domainKey = `.${dom}`;
          }
        }
      }

      let bucket = this.domains.get(domainKey);
      if (!bucket) {
        bucket = new Map<string, string>();
        this.domains.set(domainKey, bucket);
      }
      bucket.set(name, val);
    }
  }

  headerFor(url: URL): string {
    const host = url.hostname.toLowerCase();
    const merged = new Map<string, string>();
    for (const [key, bucket] of this.domains.entries()) {
      const matches = key.startsWith(".")
        ? host === key.slice(1) || host.endsWith(key)
        : host === key;
      if (!matches) continue;
      for (const [k, v] of bucket.entries()) {
        merged.set(k, v);
      }
    }
    if (merged.size === 0) return "";
    const pairs: string[] = [];
    for (const [k, v] of merged.entries()) {
      pairs.push(`${k}=${v}`);
    }
    return pairs.join("; ");
  }
}

function toUint8Array(message: string | Buffer | ArrayBuffer | Uint8Array): Uint8Array {
  if (typeof message === "string") {
    return new TextEncoder().encode(message);
  }
  if (message instanceof Uint8Array) {
    return message;
  }
  return new Uint8Array(message);
}

/**
 * Starts an in-process loopback Bun HTTP + WebSocket-to-raw-TCP server.
 * Serves the CleverFlash WebView files, proxies cross-origin SWF HTTP/HTTPS
 * traffic without CORS failures, and tunnels allowlisted Flash Socket /
 * XMLSocket connections straight to upstream TCP servers using `Bun.connect`.
 */
export function startLocalBridgeServer(options: LocalBridgeOptions): LocalBridgeHandle {
  const { config, viewsDir, runtimeDir } = options;
  const cookieJar = new MemoryCookieJar();
  const activeWs = new Set<ServerWebSocket<WsBridgeData>>();

  const server = Bun.serve<WsBridgeData>({
    hostname: "127.0.0.1",
    port: options.port ?? 0,

    async fetch(req, srv): Promise<Response | undefined> {
      const url = new URL(req.url);
      const path = url.pathname;

      // 1. WebSocket <-> Raw TCP bridge endpoint
      if (path === "/ws") {
        const host = (url.searchParams.get("host") ?? "").trim();
        const portNum = Number(url.searchParams.get("port") ?? "0");
        if (!host || !Number.isInteger(portNum) || portNum < 1 || portNum > 65535) {
          return new Response("Missing or invalid ?host=...&port=...", { status: 400 });
        }
        if (!isTcpTargetAllowed(config.allowedTcpRules, host, portNum)) {
          return new Response("Target host:port is not in allowedTcpHosts", { status: 403 });
        }
        const upgraded = srv.upgrade(req, {
          data: {
            targetHost: host,
            targetPort: portNum,
            state: { kind: "connecting", pending: [] },
          },
        });
        return upgraded
          ? undefined
          : new Response("WebSocket upgrade failed", { status: 400 });
      }

      // 2. Runtime client configuration
      if (path === "/config.json") {
        const boundPort = srv.port ?? 0;
        const payload: ClientConfigPayload = {
          windowTitle: config.windowTitle,
          swfUrl: config.swfUrl,
          baseUrl: config.baseUrl,
          flashvars: config.flashvars,
          showToolbar: config.showToolbar,
          showHud: config.showHud,
          debugLogs: config.debugLogs,
          wsProxyUrl: `ws://127.0.0.1:${boundPort}/ws?host={host}&port={port}`,
          httpProxyBase: `http://127.0.0.1:${boundPort}/proxy`,
        };
        return Response.json(payload, { headers: { "Cache-Control": "no-store" } });
      }

      // 3. CORS-free HTTP/HTTPS reverse proxy for SWF/asset fetches & login POSTs
      if (path === "/proxy") {
        const rawTarget = (url.searchParams.get("url") ?? "").trim();
        let target: URL;
        try {
          target = new URL(rawTarget);
        } catch {
          return new Response("Invalid proxy target URL", { status: 400 });
        }
        if (target.protocol !== "http:" && target.protocol !== "https:") {
          return new Response("Only http:// and https:// targets are permitted", { status: 403 });
        }
        const boundPort = srv.port ?? 0;
        if (
          (target.hostname === "127.0.0.1" || target.hostname === "localhost") &&
          Number(target.port || (target.protocol === "https:" ? 443 : 80)) === boundPort
        ) {
          return new Response("Proxy loop blocked", { status: 400 });
        }

        const outHeaders = new Headers();
        const ct = req.headers.get("content-type");
        if (ct) outHeaders.set("Content-Type", ct);
        const cookieHeader = cookieJar.headerFor(target);
        if (cookieHeader) outHeaders.set("Cookie", cookieHeader);
        outHeaders.set("User-Agent", "CleverFlash/1.0 Electrobun");

        const method = req.method === "POST" ? "POST" : "GET";
        const body = method === "POST" ? await req.arrayBuffer() : undefined;

        try {
          const upstream = await fetch(target.href, {
            method,
            headers: outHeaders,
            body,
            redirect: "follow",
          });
          const finalUrl = upstream.url || target.href;
          try {
            cookieJar.store(new URL(finalUrl), upstream.headers);
          } catch {
            cookieJar.store(target, upstream.headers);
          }
          const respBytes = await upstream.arrayBuffer();
          const respHeaders = new Headers();
          const upstreamCt = upstream.headers.get("content-type");
          if (upstreamCt) respHeaders.set("Content-Type", upstreamCt);
          respHeaders.set("X-CF-Final-URL", finalUrl);
          respHeaders.set("Cache-Control", "no-store");
          return new Response(respBytes, {
            status: upstream.status,
            headers: respHeaders,
          });
        } catch (err) {
          const detail = err instanceof Error ? err.message : String(err);
          return new Response(`Upstream fetch failed: ${detail}`, { status: 502 });
        }
      }

      // 4. Static CleverFlash WASM runtime files
      if (path.startsWith("/runtime/")) {
        return serveStaticFile(runtimeDir, path.slice("/runtime/".length));
      }

      // 5. WebView frontend files
      const viewFile = path === "/" ? "index.html" : path.slice(1);
      return serveStaticFile(viewsDir, viewFile);
    },

    websocket: {
      open(ws) {
        activeWs.add(ws);
        const { targetHost, targetPort } = ws.data;

        void Bun.connect<undefined>({
          hostname: targetHost,
          port: targetPort,
          socket: {
            open(sock) {
              if (ws.data.state.kind === "closed") {
                sock.end();
                return;
              }
              const pending =
                ws.data.state.kind === "connecting" ? ws.data.state.pending : [];
              const writeQueue = [...pending];
              ws.data.state = { kind: "open", socket: sock, writeQueue };
              flushTcpWriteQueue(sock, writeQueue);
            },
            data(_sock, chunk) {
              if (ws.data.state.kind === "closed") return;
              try {
                ws.sendBinary(chunk);
              } catch {
                ws.data.state = { kind: "closed" };
                try {
                  ws.close();
                } catch {
                  // ignore close race
                }
              }
            },
            drain(sock) {
              if (ws.data.state.kind === "open") {
                flushTcpWriteQueue(sock, ws.data.state.writeQueue);
              }
            },
            close() {
              ws.data.state = { kind: "closed" };
              try {
                ws.close();
              } catch {
                // ignore already closed
              }
            },
            error() {
              ws.data.state = { kind: "closed" };
              try {
                ws.close(1011, "Upstream TCP error");
              } catch {
                // ignore already closed
              }
            },
          },
        }).catch(() => {
          ws.data.state = { kind: "closed" };
          try {
            ws.close(1011, "Upstream TCP connect failed");
          } catch {
            // ignore already closed
          }
        });
      },

      message(ws, message) {
        const bytes = toUint8Array(message);
        if (bytes.byteLength === 0) return;

        switch (ws.data.state.kind) {
          case "connecting":
            ws.data.state.pending.push(bytes.slice());
            break;
          case "open":
            ws.data.state.writeQueue.push(bytes.slice());
            flushTcpWriteQueue(ws.data.state.socket, ws.data.state.writeQueue);
            break;
          case "closed":
            break;
          default: {
            const _exhaustive: never = ws.data.state;
            return _exhaustive;
          }
        }
      },

      close(ws) {
        activeWs.delete(ws);
        const prev = ws.data.state;
        ws.data.state = { kind: "closed" };
        if (prev.kind === "open") {
          try {
            prev.socket.end();
          } catch {
            // ignore already closed
          }
        }
      },
    },
  });

  const boundPort = server.port ?? options.port ?? 0;
  const baseUrl = `http://127.0.0.1:${boundPort}/`;
  const wsProxyUrl = `ws://127.0.0.1:${boundPort}/ws?host={host}&port={port}`;

  return {
    port: boundPort,
    baseUrl,
    wsProxyUrl,
    stop() {
      for (const ws of activeWs) {
        const prev = ws.data.state;
        ws.data.state = { kind: "closed" };
        if (prev.kind === "open") {
          try {
            prev.socket.end();
          } catch {
            // ignore
          }
        }
        try {
          ws.close();
        } catch {
          // ignore
        }
      }
      activeWs.clear();
      server.stop(true);
    },
  };
}
