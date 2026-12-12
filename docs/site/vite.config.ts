import {execSync} from 'node:child_process';
import path from 'node:path';
import {fileURLToPath} from 'node:url';
import react from '@vitejs/plugin-react';
import {defineConfig} from 'vite';

const here = path.dirname(fileURLToPath(import.meta.url));
const repo = path.resolve(here, '../..');

/** The release the site advertises: IRON_VERSION, else the latest tag. */
function ironVersion(): string {
  if (process.env.IRON_VERSION) return process.env.IRON_VERSION;
  try {
    return execSync('git describe --tags --abbrev=0', {cwd: repo, stdio: ['ignore', 'pipe', 'ignore']})
      .toString()
      .trim();
  } catch {
    return 'unreleased';
  }
}

export default defineConfig({
  plugins: [react()],
  define: {__IRON_VERSION__: JSON.stringify(ironVersion())},
  resolve: {alias: {'@repo': repo}},
  server: {fs: {allow: [repo]}},
  ssr: {noExternal: [/^@astryxdesign\//]},
  build: {emptyOutDir: true},
});
