// Builds one platform package: the extension, the ironls of that platform and
// the standard library ironls analyzes against.
//
//   IRONLS_PATH        the server to bundle (default: build/ironls of this clone)
//   IRON_VSIX_TARGET   vsce target (default: this host). One of linux-x64,
//                      darwin-arm64, darwin-x64, win32-x64.
//   IRON_VSIX_VERSION  the Iron version of that server. Required when the
//                      server cannot run on this host; otherwise it is asked,
//                      and a value given here must agree with its answer.
//   IRON_VSIX_REPACKAGING  which package of a release that is already on the
//                      Marketplace (docs/versioning.md): 0 is the package
//                      made with the release. Default: the latest repackaging
//                      recorded in marketplace.mjs.
//   IRON_VSIX_STDLIB   the standard library to bundle (default: src/stdlib)
//   IRON_VSIX_OUT      the file to write (default: iron-lsp.vsix here)
import { chmodSync, copyFileSync, cpSync, existsSync, mkdtempSync, mkdirSync, rmSync, statSync, readFileSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { dirname, join, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';
import { execFileSync, spawnSync } from 'node:child_process';
import { createVSIX } from '@vscode/vsce';
import { packageVersion, platforms } from './marketplace.mjs';

const root = dirname(fileURLToPath(import.meta.url));
const repo = resolve(root, '../..');
const host = process.platform + '-' + process.arch;
const target = process.env.IRON_VSIX_TARGET || host;
if (!platforms[target]) throw new Error(`No Iron release for the target ${target}. Targets: ${Object.keys(platforms).join(', ')}`);
const name = target.startsWith('win32') ? 'ironls.exe' : 'ironls';
const binary = process.env.IRONLS_PATH ?? join(repo, 'build', name);
if (!existsSync(binary)) throw new Error(`Build the native ironls target first, or set IRONLS_PATH. Expected ${binary}`);
const stdlib = process.env.IRON_VSIX_STDLIB ?? join(repo, 'src/stdlib');
if (!existsSync(join(stdlib, 'io.iron'))) throw new Error(`No Iron standard library at ${stdlib}`);

function reported() {
  const report = spawnSync(binary, ['--version', '--json'], { encoding: 'utf8', timeout: 120000 });
  try { return JSON.parse(report.stdout).version; } catch { /* Older ironls supports plain text only. */ }
  const text = execFileSync(binary, ['--version'], { encoding: 'utf8', timeout: 120000 });
  return /^ironls\s+(\S+)/.exec(text)?.[1];
}
let iron = process.env.IRON_VSIX_VERSION;
if (target === host) {
  const answer = reported();
  if (!answer) throw new Error(`${binary} does not report a version`);
  if (iron && iron !== answer) throw new Error(`IRON_VSIX_VERSION is ${iron} but ${binary} reports ${answer}`);
  iron = answer;
} else if (!iron) {
  throw new Error(`${binary} is built for ${target} and cannot be asked for its version on ${host}: set IRON_VSIX_VERSION`);
}
const which = process.env.IRON_VSIX_REPACKAGING;
if (which !== undefined && !/^\d+$/.test(which)) throw new Error('IRON_VSIX_REPACKAGING is a number: ' + which);
const { version, preRelease, repackaging } = packageVersion(iron, which === undefined ? undefined : Number(which));

const stage = mkdtempSync(join(tmpdir(), 'iron-vsix-'));
const server = join(stage, 'server');
try {
  for (const asset of ['package.json', 'dist/extension.js', 'syntaxes/iron.tmLanguage.json', 'snippets', 'language-configuration.json',
    'README.md', 'CHANGELOG.md', 'LICENSE', 'icon.png', '.vscodeignore']) {
    cpSync(join(root, asset), join(stage, asset), { recursive: true });
  }
  // The source map stays out of the package, so the bundle must not name it.
  const bundle = join(stage, 'dist/extension.js');
  writeFileSync(bundle, readFileSync(bundle, 'utf8').replace(/\n\/\/# sourceMappingURL=.*\n?$/, '\n'));
  const file = join(stage, 'package.json');
  const pkg = JSON.parse(readFileSync(file, 'utf8'));
  pkg.version = version;
  // Only the sources are needed to build; the installed extension runs none of this.
  for (const key of ['scripts', 'devDependencies', 'overrides']) delete pkg[key];
  writeFileSync(file, JSON.stringify(pkg, null, 2) + '\n');
  mkdirSync(join(server, 'bin'), { recursive: true });
  copyFileSync(binary, join(server, 'bin', name));
  chmodSync(join(server, 'bin', name), 0o755);
  cpSync(stdlib, join(server, 'lib/stdlib'), {
    recursive: true,
    filter: (source) => statSync(source).isDirectory() || source.endsWith('.iron'),
  });
  const out = resolve(process.env.IRON_VSIX_OUT ?? join(root, 'iron-lsp.vsix'));
  await createVSIX({ cwd: stage, packagePath: out, target, preRelease, dependencies: false });
  console.log(`${out}: iron-lsp ${version} for ${target}${preRelease ? ' (pre-release)' : ''}, ironls ${iron}` +
    (repackaging ? `, repackaging ${repackaging}` : ''));
} finally {
  rmSync(stage, { recursive: true, force: true });
}
