import type { ElectrobunConfig } from "electrobun";

export default {
  app: {
    name: "CleverFlash",
    identifier: "org.cleverflash.electrobun-example",
    version: "1.0.2",
  },
  build: {
    bun: {
      entrypoint: "src/bun/index.ts",
    },
    copy: {
      "app.config.json": "assets/app.config.json",
      "src/views/index.html": "assets/views/index.html",
      "src/views/player.mjs": "assets/views/player.mjs",
      "assets/runtime": "assets/runtime",
    },
  },
} satisfies ElectrobunConfig;
