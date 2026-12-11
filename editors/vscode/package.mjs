import { chmodSync, copyFileSync, cpSync, existsSync, mkdtempSync, mkdirSync, rmSync, statSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { dirname, join, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';
import { createVSIX } from '@vscode/vsce';

const root = dirname(fileURLToPath(import.meta.url));
const repo = resolve(root, '../..');
const name = process.platform === 'win32' ? 'ironls.exe' : 'ironls';
const binary = process.env.IRONLS_PATH ?? join(repo, 'build', name);
if (!existsSync(binary)) throw new Error(`Build the native ironls target first, or set IRONLS_PATH. Expected ${binary}`);
const stage = mkdtempSync(join(tmpdir(), 'iron-vsix-'));
const server = join(stage, 'server');
try {
  for (const asset of ['package.json', 'dist/extension.js', 'syntaxes/iron.tmLanguage.json', 'snippets', 'language-configuration.json',
    'README.md', 'CHANGELOG.md', 'LICENSE', 'icon.png', '.vscodeignore']) {
    cpSync(join(root, asset), join(stage, asset), { recursive: true });
  }
  mkdirSync(join(server, 'bin'), { recursive: true });
  copyFileSync(binary, join(server, 'bin', name));
  chmodSync(join(server, 'bin', name), 0o755);
  cpSync(join(repo, 'src/stdlib'), join(server, 'lib/stdlib'), {
    recursive: true,
    filter: (source) => statSync(source).isDirectory() || source.endsWith('.iron'),
  });
  await createVSIX({
    cwd: stage, packagePath: join(root, 'iron-lsp.vsix'),
    target: process.platform + '-' + process.arch, dependencies: false,
  });
} finally {
  rmSync(stage, { recursive: true, force: true });
}
