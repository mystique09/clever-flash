import { loadAppConfigFromFile } from "./config.ts";
import { resolveAssetPaths } from "./paths.ts";
import { startLocalBridgeServer } from "./bridge.ts";

const paths = resolveAssetPaths(import.meta.dir);
const config = loadAppConfigFromFile(paths.configPath);
const port = Number(process.env.CF_PORT ?? "9345");

const bridge = startLocalBridgeServer({
  config,
  viewsDir: paths.viewsDir,
  runtimeDir: paths.runtimeDir,
  port: Number.isInteger(port) && port >= 0 && port <= 65535 ? port : 9345,
});

process.stdout.write(
  `CleverFlash Electrobun bridge server listening at ${bridge.baseUrl}\n` +
    `WebSocket <-> TCP bridge endpoint: ${bridge.wsProxyUrl}\n` +
    `Press Ctrl+C to stop.\n`
);

process.on("SIGINT", () => {
  bridge.stop();
  process.exit(0);
});

process.on("SIGTERM", () => {
  bridge.stop();
  process.exit(0);
});
