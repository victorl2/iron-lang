import {execFileSync} from 'node:child_process';
import path from 'node:path';
import {fileURLToPath} from 'node:url';
import react from '@vitejs/plugin-react';
import {defineConfig, type Plugin} from 'vite';
import {benchmarkData, withoutSamples} from './scripts/benchmarks.mjs';

const here = path.dirname(fileURLToPath(import.meta.url));
const repo = path.resolve(here, '../..');

/** The release the site advertises: IRON_VERSION, else the latest release tag. */
function ironVersion(): string {
  if (process.env.IRON_VERSION) return process.env.IRON_VERSION;
  try {
    // The release main descends from, as pages.yml names it: never the rolling `dev` or a toolchain tag.
    return execFileSync(
      'git',
      ['describe', '--first-parent', '--tags', '--match', 'v[0-9]*.[0-9]*.[0-9]*', '--abbrev=0'],
      {cwd: repo, stdio: ['ignore', 'pipe', 'ignore']},
    )
      .toString()
      .trim();
  } catch {
    return 'unreleased';
  }
}

/**
 * The Markdown the pages render is the released view of the source: what is
 * marked as merged after the latest release is left out
 * (scripts/released_docs.py, docs/dev/site-and-releases.md). One
 * implementation, shared with the llms files and the released doc tests.
 * A sample of content/samples is the file as of the release tag.
 */
function releasedDocs(): Plugin {
  const script = path.join(repo, 'scripts', 'released_docs.py');
  const samples = path.join(repo, 'docs', 'site', 'content', 'samples');
  return {
    name: 'iron-released-docs',
    enforce: 'pre',
    load(id) {
      const [file, query] = id.split('?');
      // A sample of the landing page is shown as the release tag has it.
      const sample = file.endsWith('.iron') && path.resolve(path.dirname(file)) === samples;
      if (query !== 'raw' || !(file.endsWith('.md') || sample)) return null;
      this.addWatchFile(file);
      this.addWatchFile(script);
      let text: string;
      try {
        text = execFileSync('python3', [script, 'view', file], {encoding: 'utf8', maxBuffer: 1 << 28});
      } catch (error) {
        throw new Error(`the released view of ${file} could not be made (python3 is needed): ${String(error)}`);
      }
      return `export default ${JSON.stringify(text)}`;
    },
  };
}

const benchmarks = benchmarkData(path.join(repo, 'bench/site/export.py'));

/** The data of the benchmark section with every sample, as a file to download. */
function benchmarkDownload(): Plugin {
  return {
    name: 'iron-benchmark-data',
    generateBundle() {
      this.emitFile({type: 'asset', fileName: 'benchmarks.json', source: JSON.stringify(benchmarks, null, 1)});
    },
  };
}

export default defineConfig({
  plugins: [releasedDocs(), benchmarkDownload(), react()],
  define: {
    __IRON_VERSION__: JSON.stringify(ironVersion()),
    __IRON_BENCHMARKS__: JSON.stringify(withoutSamples(benchmarks.runs)),
  },
  resolve: {alias: {'@repo': repo}},
  server: {fs: {allow: [repo]}},
  ssr: {noExternal: [/^@astryxdesign\//]},
  build: {emptyOutDir: true},
});
