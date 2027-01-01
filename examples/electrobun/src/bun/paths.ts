import { existsSync } from "node:fs";
import { join, resolve } from "node:path";

export interface ResolvedAssetPaths {
  readonly configPath: string;
  readonly viewsDir: string;
  readonly runtimeDir: string;
}

function firstExisting(candidates: readonly string[]): string {
  for (const c of candidates) {
    if (existsSync(c)) return c;
  }
  return candidates[0] ?? process.cwd();
}

/**
 * Locate bundled assets cleanly in both:
 *   1. Packaged Electrobun builds (`Resources/app/bun/index.js` -> `../assets/...`)
 *   2. Direct Bun development runs (`examples/electrobun/src/bun/index.ts`)
 */
export function resolveAssetPaths(metaDir: string, cwd: string = process.cwd()): ResolvedAssetPaths {
  const pkgAssetsDir = resolve(metaDir, "..", "assets");
  const pkgRootAssetsDir = resolve(metaDir, "..", "..", "assets");
  const devRoot = resolve(metaDir, "..", "..");

  const configPath = firstExisting([
    join(pkgAssetsDir, "app.config.json"),
    join(pkgRootAssetsDir, "app.config.json"),
    join(devRoot, "app.config.json"),
    join(cwd, "app.config.json"),
  ]);

  const viewsDir = firstExisting([
    join(pkgAssetsDir, "views"),
    join(pkgRootAssetsDir, "views"),
    join(devRoot, "src", "views"),
    join(cwd, "src", "views"),
  ]);

  const runtimeDir = firstExisting([
    join(pkgAssetsDir, "runtime"),
    join(pkgRootAssetsDir, "runtime"),
    join(devRoot, "assets", "runtime"),
    join(cwd, "assets", "runtime"),
  ]);

  return { configPath, viewsDir, runtimeDir };
}
