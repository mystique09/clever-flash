import { describe, expect, test } from "bun:test";
import { join, resolve } from "node:path";
import {
  isTcpTargetAllowed,
  parseAppConfig,
  parseTcpAllowRule,
} from "../src/bun/config.ts";
import { startLocalBridgeServer } from "../src/bun/bridge.ts";

describe("TCP allowlist rules", () => {
  test("parses exact, port-wildcard, and subdomain-wildcard rules while rejecting open proxy", () => {
    const exact = parseTcpAllowRule("game.example.com:5588");
    expect(exact).toEqual({ kind: "exact", host: "game.example.com", port: 5588 });

    const wildPort = parseTcpAllowRule("127.0.0.1:*");
    expect(wildPort).toEqual({ kind: "exact", host: "127.0.0.1", port: null });

    const wildHost = parseTcpAllowRule("*.example.com:5588");
    expect(wildHost).toEqual({ kind: "wildcardSuffix", suffix: ".example.com", port: 5588 });

    expect(parseTcpAllowRule("*:*")).toBeNull();
    expect(parseTcpAllowRule("*:5588")).toBeNull();
    expect(parseTcpAllowRule("badhost")).toBeNull();

    const rules = [exact, wildPort, wildHost].filter((r) => r !== null);
    expect(isTcpTargetAllowed(rules, "game.example.com", 5588)).toBe(true);
    expect(isTcpTargetAllowed(rules, "node7.example.com", 5588)).toBe(true);
    expect(isTcpTargetAllowed(rules, "node7.example.com", 9999)).toBe(false);
    expect(isTcpTargetAllowed(rules, "evil.org", 5588)).toBe(false);
    expect(isTcpTargetAllowed(rules, "127.0.0.1", 12345)).toBe(true);
  });
});

describe("in-process Bun WebSocket <-> TCP bridge", () => {
  test("tunnels binary payloads to an allowlisted TCP server and rejects disallowed hosts", async () => {
    const tcpServer = Bun.listen({
      hostname: "127.0.0.1",
      port: 0,
      socket: {
        data(socket, data) {
          socket.write(data);
        },
      },
    });

    const exampleRoot = resolve(import.meta.dir, "..");
    const cfg = parseAppConfig({
      allowedTcpHosts: [`127.0.0.1:${tcpServer.port}`],
    });
    const bridge = startLocalBridgeServer({
      config: cfg,
      viewsDir: join(exampleRoot, "src", "views"),
      runtimeDir: join(exampleRoot, "assets", "runtime"),
      port: 0,
    });

    try {
      // Disallowed host must receive HTTP 403
      const blocked = await fetch(
        `http://127.0.0.1:${bridge.port}/ws?host=example.org&port=5588`
      );
      expect(blocked.status).toBe(403);

      // Config endpoint exposes live ephemeral loopback URLs
      const cfgResp = await fetch(`http://127.0.0.1:${bridge.port}/config.json`);
      expect(cfgResp.status).toBe(200);
      const clientCfg: unknown = await cfgResp.json();
      expect(
        typeof clientCfg === "object" &&
          clientCfg !== null &&
          "wsProxyUrl" in clientCfg &&
          clientCfg.wsProxyUrl === `ws://127.0.0.1:${bridge.port}/ws?host={host}&port={port}`
      ).toBe(true);

      // Real binary round-trip over WebSocket -> Bun.connect -> TCP echo server
      const wsUrl = `ws://127.0.0.1:${bridge.port}/ws?host=127.0.0.1&port=${tcpServer.port}`;
      const echoed = await new Promise<Uint8Array>((resolveEcho, rejectEcho) => {
        const ws = new WebSocket(wsUrl);
        ws.binaryType = "arraybuffer";
        const payload = new Uint8Array([0x3c, 0x6d, 0x73, 0x67, 0x2f, 0x3e, 0x00]);
        ws.onopen = () => ws.send(payload);
        ws.onmessage = (ev) => {
          ws.close();
          if (ev.data instanceof ArrayBuffer) {
            resolveEcho(new Uint8Array(ev.data));
          } else {
            rejectEcho(new Error("Expected binary ArrayBuffer WebSocket frame"));
          }
        };
        ws.onerror = () => rejectEcho(new Error("WebSocket echo failed"));
      });

      expect(Array.from(echoed)).toEqual([0x3c, 0x6d, 0x73, 0x67, 0x2f, 0x3e, 0x00]);
    } finally {
      bridge.stop();
      tcpServer.stop(true);
    }
  });
});
