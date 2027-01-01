/**
 * Syncs CleverFlash WASM runtime files into `assets/runtime/` so Electrobun's
 * `build.copy` can bundle them cleanly (Electrobun forbids `..` in copy keys).
 *
 * Works in two modes:
 *   1. Inside the CleverFlash monorepo: copies directly from `../../web` and `../../dist`.
 *   2. Standalone / forked repo: downloads `CleverFlash-web-wasm.zip` from GitHub Releases.
 */
import { copyFileSync, existsSync, mkdirSync, rmSync, writeFileSync } from "node:fs";
import { join, resolve } from "node:path";

const EXAMPLE_ROOT = resolve(import.meta.dir, "..");
const RUNTIME_DIR = join(EXAMPLE_ROOT, "assets", "runtime");
const MONOREPO_ROOT = resolve(EXAMPLE_ROOT, "..", "..");

const RELEASE_TAG = process.env.CLEVERFLASH_RELEASE_TAG ?? "latest";
const RELEASE_URL =
  RELEASE_TAG === "latest"
    ? "https://github.com/mystique09/clever-flash/releases/latest/download/CleverFlash-web-wasm.zip"
    : `https://github.com/mystique09/clever-flash/releases/download/${RELEASE_TAG}/CleverFlash-web-wasm.zip`;

mkdirSync(RUNTIME_DIR, { recursive: true });

const localSources: readonly { readonly src: string; readonly dst: string; readonly optional?: boolean }[] = [
  { src: join(MONOREPO_ROOT, "web", "app.mjs"), dst: join(RUNTIME_DIR, "app.mjs") },
  { src: join(MONOREPO_ROOT, "web", "webgl2_renderer.mjs"), dst: join(RUNTIME_DIR, "webgl2_renderer.mjs") },
  { src: join(MONOREPO_ROOT, "web", "webgpu_renderer.mjs"), dst: join(RUNTIME_DIR, "webgpu_renderer.mjs") },
  { src: join(MONOREPO_ROOT, "dist", "clever_flash.wasm"), dst: join(RUNTIME_DIR, "clever_flash.wasm") },
  { src: join(MONOREPO_ROOT, "assets", "logo.png"), dst: join(RUNTIME_DIR, "logo.png"), optional: true },
];

const hasLocalMono = localSources
  .filter((item) => !item.optional)
  .every((item) => existsSync(item.src));

if (hasLocalMono) {
  for (const item of localSources) {
    if (existsSync(item.src)) {
      copyFileSync(item.src, item.dst);
    }
  }
  process.stdout.write(`Synced CleverFlash runtime from local repo -> ${RUNTIME_DIR}\n`);
  process.exit(0);
}

const alreadySynced =
  existsSync(join(RUNTIME_DIR, "clever_flash.wasm")) &&
  existsSync(join(RUNTIME_DIR, "app.mjs")) &&
  existsSync(join(RUNTIME_DIR, "webgl2_renderer.mjs")) &&
  existsSync(join(RUNTIME_DIR, "webgpu_renderer.mjs"));

if (alreadySynced && process.env.FORCE_SYNC !== "1") {
  process.stdout.write(`CleverFlash runtime already present in ${RUNTIME_DIR}\n`);
  process.exit(0);
}

process.stdout.write(`Downloading CleverFlash WASM bundle from ${RELEASE_URL}...\n`);
const resp = await fetch(RELEASE_URL, { redirect: "follow" });
if (!resp.ok) {
  throw new Error(`Failed to download ${RELEASE_URL} (HTTP ${resp.status})`);
}

const zipPath = join(RUNTIME_DIR, "CleverFlash-web-wasm.zip");
const tmpExtract = join(RUNTIME_DIR, "_extract");
writeFileSync(zipPath, new Uint8Array(await resp.arrayBuffer()));
rmSync(tmpExtract, { recursive: true, force: true });
mkdirSync(tmpExtract, { recursive: true });

const unzipCmd =
  process.platform === "win32"
    ? ["powershell", "-NoProfile", "-Command", `Expand-Archive -Path '${zipPath}' -DestinationPath '${tmpExtract}' -Force`]
    : ["unzip", "-o", zipPath, "-d", tmpExtract];

const proc = Bun.spawnSync(unzipCmd, { stdout: "inherit", stderr: "inherit" });
if (proc.exitCode !== 0) {
  throw new Error(`Failed to extract ${zipPath} (exit code ${proc.exitCode})`);
}

copyFileSync(join(tmpExtract, "web", "app.mjs"), join(RUNTIME_DIR, "app.mjs"));
copyFileSync(join(tmpExtract, "web", "webgl2_renderer.mjs"), join(RUNTIME_DIR, "webgl2_renderer.mjs"));
if (existsSync(join(tmpExtract, "web", "webgpu_renderer.mjs"))) {
  copyFileSync(join(tmpExtract, "web", "webgpu_renderer.mjs"), join(RUNTIME_DIR, "webgpu_renderer.mjs"));
}
copyFileSync(join(tmpExtract, "dist", "clever_flash.wasm"), join(RUNTIME_DIR, "clever_flash.wasm"));

rmSync(tmpExtract, { recursive: true, force: true });
rmSync(zipPath, { force: true });
process.stdout.write(`Synced CleverFlash runtime from GitHub Release -> ${RUNTIME_DIR}\n`);
