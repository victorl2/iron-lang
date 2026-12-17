import * as fs from 'node:fs';
import { createHash } from 'node:crypto';
import { execFileSync } from 'node:child_process';
import * as path from 'node:path';
import { createVSIX } from '@vscode/vsce';
import { runTests } from '@vscode/test-electron';
import { platformName } from '../../src/release';

export const first = '6.0.0-alpha.dev.9+g11111111';
export const next = '6.0.0-alpha.dev.10+g22222222';

export async function testChannel(root: string, extension: string, options: Parameters<typeof runTests>[0]): Promise<void> {
  if (process.platform === 'win32') return; // Fixture executables use a POSIX shell.
  const server = [process.env.IRONLS_PATH, path.join(extension, 'server/bin/ironls'),
    ...(process.env.PATH ?? '').split(path.delimiter).map(dir => path.join(dir, 'ironls'))]
    .find((file): file is string => Boolean(file && path.isAbsolute(file) && fs.existsSync(file)));
  if (!server) throw new Error('The development channel fixture needs a native ironls');
  const stage = path.join(root, 'extension');
  const assets = path.join(root, 'assets');
  const installed = path.join(root, 'installed');
  fs.mkdirSync(assets);
  fs.mkdirSync(path.join(stage, 'server/bin'), { recursive: true });
  // An installed package has the names vsce gave these files.
  const present = (...names: string[]) => names.find(name => fs.existsSync(path.join(extension, name)))!;
  for (const name of ['package.json', 'dist/extension.js', 'snippets', 'syntaxes', 'language-configuration.json',
    'icon.png', present('README.md', 'readme.md'), present('LICENSE', 'LICENSE.txt')]) {
    fs.mkdirSync(path.dirname(path.join(stage, name)), { recursive: true });
    fs.cpSync(path.join(extension, name), path.join(stage, name), { recursive: true });
  }
  const setVersion = (version: string) => {
    const json = path.join(stage, 'package.json');
    const pkg = JSON.parse(fs.readFileSync(json, 'utf8'));
    pkg.version = version.replace('+g', '.g');
    fs.writeFileSync(json, JSON.stringify(pkg));
    const number = version === next ? 10 : 9;
    const build = { version, base: '6.0.0-alpha', dev: number, commit: (number === 10 ? '2' : '1').repeat(40), date: '2026-12-11' };
    fs.writeFileSync(path.join(stage, 'server/bin/ironls'),
      '#!/bin/sh\nif [ "$1" = --version ]; then echo \'' + JSON.stringify(build) +
      '\'; exit 0; fi\nexec "$IRON_CHANNEL_TEST_SERVER" "$@"\n', { mode: 0o755 });
    return build;
  };
  const build = setVersion(next);
  const host = platformName();
  const vsix = 'iron-lsp-' + host + '.vsix';
  await createVSIX({ cwd: stage, packagePath: path.join(assets, vsix), dependencies: false });
  // The same package under another publisher: the update must refuse it,
  // since VS Code would install it beside the running extension (#2004).
  // (A variable, so that test/marketplace.test.mjs, which refuses any other
  // spelling of the identifier, still finds accidental ones.)
  const otherPublisher = 'iron-lang';
  const other = 'other-publisher-' + vsix;
  const setPublisher = (publisher: string) => {
    const json = path.join(stage, 'package.json');
    fs.writeFileSync(json, JSON.stringify({ ...JSON.parse(fs.readFileSync(json, 'utf8')), publisher }));
  };
  const publisher = JSON.parse(fs.readFileSync(path.join(stage, 'package.json'), 'utf8')).publisher;
  setPublisher(otherPublisher);
  await createVSIX({ cwd: stage, packagePath: path.join(assets, other), dependencies: false });
  setPublisher(publisher);
  setVersion(first);

  const prefix = path.join(root, 'prefix');
  fs.mkdirSync(path.join(prefix, 'bin'), { recursive: true });
  for (const name of ['iron', 'ironc']) {
    fs.writeFileSync(path.join(prefix, 'bin', name), '#!/bin/sh\necho \'' + JSON.stringify(build) + '\'\n', { mode: 0o755 });
  }
  const suffix = next.replace('+', '.') + '-' + host;
  const cli = 'iron-' + suffix + '.tar.gz';
  execFileSync('tar', ['-czf', path.join(assets, cli), '-C', prefix, '.']);
  const rt = 'iron-rt-' + suffix;
  fs.mkdirSync(path.join(prefix, rt));
  fs.writeFileSync(path.join(prefix, rt, 'rt.txt'), 'iron-rt 2\nversion ' + next + '\ncommit 22222222\ntarget ' + host + '\n');
  execFileSync('tar', ['-czf', path.join(assets, rt + '.tar.gz'), '-C', prefix, rt]);
  const entries = [vsix, cli, rt + '.tar.gz'].map(name => {
    const bytes = fs.readFileSync(path.join(assets, name));
    return { name, size: bytes.length, sha256: createHash('sha256').update(bytes).digest('hex') };
  });
  fs.writeFileSync(path.join(assets, 'manifest.json'), JSON.stringify({ ...build, assets: entries }));

  const profile = path.join(root, 'profile');
  const folder = path.join(root, 'channel-workspace');
  fs.mkdirSync(folder);
  const launchArgs = [folder, '--disable-extensions', '--disable-workspace-trust',
    '--extensions-dir=' + installed, '--user-data-dir=' + profile, '--proxy-server=http://127.0.0.1:9'];
  if (process.platform === 'darwin') launchArgs.push('--disable-gpu-sandbox');
  const env = { IRON_CHANNEL_TEST_SERVER: server, IRON_CHANNEL_TEST_ASSETS: assets,
    IRON_CHANNEL_TEST_OTHER_VSIX: other, IRON_CHANNEL_TEST_OTHER_PUBLISHER: otherPublisher };
  const launch = (extensionDevelopmentPath: string, phase: string) => runTests({
    ...options, launchArgs, extensionDevelopmentPath, extensionTestsPath: path.join(__dirname, 'integration'),
    extensionTestsEnv: { ...env, IRON_CHANNEL_TEST_PHASE: phase },
  });
  await launch(stage, 'update');
  const installedPath = path.join(installed, 'ironlanguage.iron-lsp-' + next.replace('+g', '.g'));
  if (!fs.existsSync(path.join(installedPath, 'server/bin/ironls'))) throw new Error('Development VSIX was not installed');
  const strangers = fs.readdirSync(installed).filter(name => name.startsWith(otherPublisher + '.iron-lsp-'));
  if (strangers.length) throw new Error('A VSIX of another publisher was installed: ' + strangers.join(', '));
  await launch(installedPath, 'reload');
}
