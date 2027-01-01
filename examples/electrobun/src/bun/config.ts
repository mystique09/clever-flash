import { readFileSync, existsSync } from "node:fs";

export type TcpAllowRule =
  | { readonly kind: "exact"; readonly host: string; readonly port: number | null }
  | { readonly kind: "wildcardSuffix"; readonly suffix: string; readonly port: number | null };

export interface AppConfig {
  readonly windowTitle: string;
  readonly width: number;
  readonly height: number;
  readonly swfUrl: string;
  readonly baseUrl: string;
  readonly flashvars: string;
  readonly allowedTcpRules: readonly TcpAllowRule[];
  readonly showToolbar: boolean;
  readonly showHud: boolean;
  readonly debugLogs: boolean;
}

export interface ClientConfigPayload {
  readonly windowTitle: string;
  readonly swfUrl: string;
  readonly baseUrl: string;
  readonly flashvars: string;
  readonly showToolbar: boolean;
  readonly showHud: boolean;
  readonly debugLogs: boolean;
  readonly wsProxyUrl: string;
  readonly httpProxyBase: string;
}

function isRecord(value: unknown): value is Record<string, unknown> {
  return typeof value === "object" && value !== null && !Array.isArray(value);
}

function readString(obj: Record<string, unknown>, key: string, fallback: string): string {
  const v = obj[key];
  return typeof v === "string" ? v.trim() : fallback;
}

function readBool(obj: Record<string, unknown>, key: string, fallback: boolean): boolean {
  const v = obj[key];
  return typeof v === "boolean" ? v : fallback;
}

function readInt(obj: Record<string, unknown>, key: string, fallback: number, min: number, max: number): number {
  const v = obj[key];
  if (typeof v !== "number" || !Number.isFinite(v)) return fallback;
  const n = Math.round(v);
  return Math.max(min, Math.min(max, n));
}

export function parseTcpAllowRule(raw: string): TcpAllowRule | null {
  const spec = raw.trim();
  if (!spec) return null;

  let hostPart = "";
  let portPart = "";

  if (spec.startsWith("[")) {
    const rb = spec.indexOf("]");
    if (rb <= 1 || spec[rb + 1] !== ":") return null;
    hostPart = spec.slice(1, rb).trim().toLowerCase();
    portPart = spec.slice(rb + 2).trim();
  } else {
    const colon = spec.lastIndexOf(":");
    if (colon <= 0) return null;
    hostPart = spec.slice(0, colon).trim().toLowerCase();
    portPart = spec.slice(colon + 1).trim();
  }

  if (!hostPart || hostPart === "*") {
    // Never allow an unrestricted open TCP proxy (*:*).
    return null;
  }

  let port: number | null = null;
  if (portPart !== "*") {
    if (!/^\d+$/.test(portPart)) return null;
    const n = Number(portPart);
    if (!Number.isInteger(n) || n < 1 || n > 65535) return null;
    port = n;
  }

  if (hostPart.startsWith("*.")) {
    const suffix = hostPart.slice(1); // ".example.com"
    if (suffix.length <= 2 || suffix.includes("*")) return null;
    return { kind: "wildcardSuffix", suffix, port };
  }

  if (hostPart.includes("*")) return null;
  return { kind: "exact", host: hostPart, port };
}

export function isTcpTargetAllowed(
  rules: readonly TcpAllowRule[],
  host: string,
  port: number
): boolean {
  const normalizedHost = host.trim().toLowerCase();
  if (!normalizedHost || !Number.isInteger(port) || port < 1 || port > 65535) {
    return false;
  }

  for (const rule of rules) {
    if (rule.port !== null && rule.port !== port) continue;
    switch (rule.kind) {
      case "exact":
        if (normalizedHost === rule.host) return true;
        break;
      case "wildcardSuffix":
        if (normalizedHost.length > rule.suffix.length && normalizedHost.endsWith(rule.suffix)) {
          return true;
        }
        break;
      default: {
        const _exhaustive: never = rule;
        return _exhaustive;
      }
    }
  }
  return false;
}

export function parseAppConfig(raw: unknown, env: Record<string, string | undefined> = {}): AppConfig {
  const obj = isRecord(raw) ? raw : {};

  const rawHosts: string[] = [];
  if (Array.isArray(obj.allowedTcpHosts)) {
    for (const item of obj.allowedTcpHosts) {
      if (typeof item === "string") rawHosts.push(item);
    }
  }
  const envAllow = (env.CF_ALLOW_TCP ?? "").trim();
  if (envAllow) {
    for (const part of envAllow.split(/[;,]/)) {
      if (part.trim()) rawHosts.push(part.trim());
    }
  }

  const allowedTcpRules: TcpAllowRule[] = [];
  for (const spec of rawHosts) {
    const parsed = parseTcpAllowRule(spec);
    if (parsed) allowedTcpRules.push(parsed);
  }
  if (allowedTcpRules.length === 0) {
    const fallback = parseTcpAllowRule("127.0.0.1:*");
    if (fallback) allowedTcpRules.push(fallback);
  }

  const envSwf = (env.CF_SWF_URL ?? "").trim();
  const envBase = (env.CF_BASE_URL ?? "").trim();
  const envVars = (env.CF_FLASHVARS ?? "").trim();

  return {
    windowTitle: readString(obj, "windowTitle", "CleverFlash"),
    width: readInt(obj, "width", 1024, 320, 3840),
    height: readInt(obj, "height", 640, 240, 2160),
    swfUrl: envSwf || readString(obj, "swfUrl", ""),
    baseUrl: envBase || readString(obj, "baseUrl", ""),
    flashvars: envVars || readString(obj, "flashvars", ""),
    allowedTcpRules,
    showToolbar: readBool(obj, "showToolbar", true),
    showHud: readBool(obj, "showHud", true),
    debugLogs: env.CF_DEBUG === "1" || readBool(obj, "debugLogs", false),
  };
}

export function loadAppConfigFromFile(
  configPath: string,
  env: Record<string, string | undefined> = process.env
): AppConfig {
  if (!existsSync(configPath)) {
    return parseAppConfig({}, env);
  }
  const text = readFileSync(configPath, "utf8");
  const parsed: unknown = JSON.parse(text);
  return parseAppConfig(parsed, env);
}
