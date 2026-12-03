import { defineConfig } from "vite";
import react from "@vitejs/plugin-react";
import * as path from "path";
import { precompress } from "./vite-plugins/precompress.js";
import { mdiIconSet } from "./vite-plugins/mdiIconSet.js";
import { startChunk } from "./vite-plugins/startChunk.js";
import { inlinePublicStyles } from "./vite-plugins/inlinePublicStyles.js";

const start = startChunk();

export default defineConfig({
    plugins: [react(), mdiIconSet(), start, inlinePublicStyles(), precompress()],
    build: {
        rolldownOptions: {
            output: {
                codeSplitting: {
                    groups: [
                        { name: "start", test: start.isStartModule, priority: 2 },
                        { name: "icons", test: /mdi-icon-set\/icon\//, minShareCount: 2, priority: 1 },
                    ],
                },
            },
        },
    },
    legacy: {
        inconsistentCjsInterop: true,
    },
    css: {
        preprocessorOptions: {
            sass: {
                api: "modern"
            }
        }
    },
    resolve: {
        alias: {
            "@": path.resolve(__dirname, "src"),
        }
    },
    server: {
        proxy: {
            "/api": {
                target: "http://localhost:6989",
                ws: true
            }
        }
    }
});
