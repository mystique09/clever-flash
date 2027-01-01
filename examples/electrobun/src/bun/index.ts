import { BrowserWindow, Utils } from "electrobun/main";
import { loadAppConfigFromFile } from "./config.ts";
import { resolveAssetPaths } from "./paths.ts";
import { startLocalBridgeServer } from "./bridge.ts";

const paths = resolveAssetPaths(import.meta.dir);
const config = loadAppConfigFromFile(paths.configPath);

// Start the in-process Bun HTTP proxy + WebSocket-to-TCP bridge on an ephemeral
// loopback port. No external sidecar binary or terminal window is required.
const bridge = startLocalBridgeServer({
  config,
  viewsDir: paths.viewsDir,
  runtimeDir: paths.runtimeDir,
  port: 0,
});

const mainWindow = new BrowserWindow({
  title: config.windowTitle,
  url: bridge.baseUrl,
  frame: {
    width: config.width,
    height: config.height,
    x: 120,
    y: 80,
  },
});

let cleanedUp = false;
function shutdown(): void {
  if (cleanedUp) return;
  cleanedUp = true;
  bridge.stop();
}

mainWindow.on("close", () => {
  shutdown();
  Utils.quit();
});

process.on("SIGINT", () => {
  shutdown();
  process.exit(0);
});

process.on("SIGTERM", () => {
  shutdown();
  process.exit(0);
});
