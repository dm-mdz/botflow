import { createRequire } from 'node:module';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { defineConfig, type Plugin } from 'vite';
import { svelte } from '@sveltejs/vite-plugin-svelte';

const UI_DIR = path.dirname(fileURLToPath(import.meta.url));
const BOOT_SPLASH_ENTRY = path.resolve(UI_DIR, 'src/lib/boot_splash_runner.ts');

interface EsbuildLike {
  build(opts: Record<string, unknown>): Promise<{ outputFiles?: Array<{ text: string }> }>;
}

function loadViteEsbuild(): EsbuildLike {
  const localReq = createRequire(import.meta.url);
  const viteReq = createRequire(localReq.resolve('vite'));
  return viteReq('esbuild') as EsbuildLike;
}

async function bundleBootSplashIife(): Promise<string> {
  const esbuild = loadViteEsbuild();
  const res = await esbuild.build({
    entryPoints: [BOOT_SPLASH_ENTRY],
    bundle: true,
    format: 'iife',
    minify: true,
    target: 'es2020',
    platform: 'browser',
    write: false,
    legalComments: 'none',
  });
  const code = res.outputFiles?.[0]?.text;
  if (!code) throw new Error('standaloneBootSplashPlugin: empty esbuild output');
  return code;
}

function standaloneBootSplashPlugin(): Plugin {
  return {
    name: 'bf-standalone-boot-splash',
    async generateBundle() {
      const source = await bundleBootSplashIife();
      this.emitFile({ type: 'asset', fileName: 'boot-splash.js', source });
    },
    configureServer(server) {
      server.middlewares.use('/boot-splash.js', async (_req, res, next) => {
        try {
          const source = await bundleBootSplashIife();
          res.statusCode = 200;
          res.setHeader('Content-Type', 'application/javascript; charset=utf-8');
          res.setHeader('Cache-Control', 'no-store');
          res.end(source);
        } catch (err) {
          next(err);
        }
      });
    },
  };
}

export default defineConfig({
  plugins: [svelte(), standaloneBootSplashPlugin()],
  base: './',
  build: {
    target: 'es2022',
    outDir: 'dist',
    assetsInlineLimit: 0,
    sourcemap: false,
    minify: 'esbuild',
  },
  server: {
    port: 5173,
    strictPort: true,
  },
});
