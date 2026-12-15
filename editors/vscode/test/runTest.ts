// Phase 6 Plan 06-03 Task 3 (EXT-04, @vscode/test-electron harness).
// Spawns a headless VSCode Electron instance and runs the e2e tests
// under test/e2e/. On macOS arm64 the GPU sandbox is disabled per
// RESEARCH Pitfall 7 so the test runner does not hang on the launch
// screen.
import * as fs from 'node:fs';
import * as os from 'node:os';
import * as path from 'node:path';
import { source } from './workspace';
import { testChannel } from './channel/fixture';
import { spawnSync } from 'node:child_process';
import { downloadAndUnzipVSCode, resolveCliArgsFromVSCodeExecutablePath, runTests } from '@vscode/test-electron';

// VS Code 1.110+ renamed the macOS bundle executable from Electron to Code,
// while @vscode/test-electron still resolves the old path. Pin the last
// compatible release line until microsoft/vscode-test#349 is fixed upstream.
const VSCODE_TEST_VERSION = '1.109.5';

// IRON_VSCODE_VSIX=<file> tests a built package instead of the sources: the
// VSIX is installed with VS Code's own command line into an empty extensions
// directory and a new profile, and the suites run against that installation.
// VS Code needs a development extension to load the tests from, so it gets
// one that contributes nothing.
async function installPackage(vsix: string, root: string): Promise<{ installed: string; host: string; args: string[] }> {
  const executable = process.env.IRON_VSCODE_TEST_EXECUTABLE ?? await downloadAndUnzipVSCode(VSCODE_TEST_VERSION);
  process.env.IRON_VSCODE_TEST_EXECUTABLE = executable;
  const extensions = path.join(root, 'extensions');
  const args = ['--extensions-dir=' + extensions, '--user-data-dir=' + path.join(root, 'user-data')];
  const [cli, ...cliArgs] = resolveCliArgsFromVSCodeExecutablePath(executable);
  const run = spawnSync(cli, [...cliArgs.filter(arg => !arg.startsWith('--extensions-dir=') && !arg.startsWith('--user-data-dir=')),
    ...args, '--install-extension', path.resolve(vsix)], { encoding: 'utf8', shell: process.platform === 'win32' });
  process.stdout.write(run.stdout ?? '');
  process.stderr.write(run.stderr ?? '');
  const found = fs.existsSync(extensions) ? fs.readdirSync(extensions).filter(name => name.startsWith('ironlanguage.iron-lsp-')) : [];
  if (run.status !== 0 || found.length !== 1) throw new Error('VS Code did not install ' + vsix);
  const host = path.join(root, 'test-host');
  fs.mkdirSync(host);
  fs.writeFileSync(path.join(host, 'package.json'), JSON.stringify({
    name: 'iron-e2e-host', publisher: 'IronLanguage', version: '0.0.0', engines: { vscode: '*' },
  }));
  return { installed: path.join(extensions, found[0]), host, args };
}

async function main(): Promise<void> {
  const root = fs.mkdtempSync(path.join(os.tmpdir(), 'iron-editor-'));
  const vsix = process.env.IRON_VSCODE_VSIX;
  const packaged = vsix ? await installPackage(vsix, root) : undefined;
  // The tests check that the server VS Code runs is the one in this directory.
  if (packaged) process.env.IRON_VSCODE_EXTENSION_PATH = packaged.installed;
  // __dirname at runtime = editors/vscode/out/test
  // extensionDevelopmentPath = editors/vscode (contains package.json + dist/)
  const extensionDevelopmentPath = packaged?.host ?? process.env.IRON_VSCODE_EXTENSION_PATH ?? path.resolve(__dirname, '..', '..');
  // extensionTestsPath = editors/vscode/out/test/e2e/index.js (compiled by tsc)
  const extensionTestsPath = path.resolve(__dirname, './e2e/index');

  const workspace = path.join(root, 'workspace');
  const physical = path.join(root, 'physical');
  fs.mkdirSync(physical);
  fs.symlinkSync(physical, workspace, process.platform === 'win32' ? 'junction' : 'dir');
  fs.writeFileSync(path.join(workspace, 'meter.iron'), source);
  fs.writeFileSync(path.join(workspace, 'obsolete.iron'), 'pub func obsolete_name() {}\n');
  fs.writeFileSync(path.join(workspace, 'closed.iron'), 'func check_closed() { println(undefined_symbol) }\n');
  const second = path.join(root, 'second');
  fs.mkdirSync(second);
  fs.writeFileSync(path.join(second, 'another.iron'), 'pub func second_folder_symbol() {\nprintln(2)\n}\n');
  fs.writeFileSync(path.join(second, 'iron.toml'), '[package]\nname = "second"\nversion = "0.1.0"\n[fmt]\nindent_width = 2\n');
  const workspaceFile = path.join(root, 'editor.code-workspace');
  const settings = process.env.IRONLS_PATH && !process.env.IRON_VSCODE_EXTENSION_PATH
    ? { 'iron.languageServer.path': process.env.IRONLS_PATH } : {};
  fs.writeFileSync(workspaceFile, JSON.stringify({ folders: [{ path: workspace }, { path: second }], settings }));
  // An installed package is the only extension in its directory; it must load.
  const launchArgs = [workspaceFile, ...(packaged ? packaged.args : ['--disable-extensions']), '--disable-workspace-trust'];
  if (process.platform === 'darwin' && process.arch === 'arm64') {
    // PITFALLS §7: macOS arm64 runners otherwise hang on GPU init.
    launchArgs.push('--disable-gpu-sandbox');
  }

  // test/e2e/index.ts writes this file once VS Code has started and
  // loaded the tests. A run that ends without it never reached a test: VS
  // Code itself did not start (on a loaded Linux runner its window was
  // reported unresponsive before the workbench opened). Only such a run is
  // tried once more; a run in which the tests started is never retried.
  const marker = path.join(root, 'started');
  const options = {
    version: VSCODE_TEST_VERSION,
    vscodeExecutablePath: process.env.IRON_VSCODE_TEST_EXECUTABLE,
    extensionDevelopmentPath,
    extensionTestsPath,
    launchArgs,
    extensionTestsEnv: { IRON_E2E_STARTED_MARKER: marker, ...(vsix ? { IRON_E2E_INSTALLED_VSIX: path.resolve(vsix) } : {}) },
  };
  async function runEditorTests(): Promise<void> {
    try {
      await runTests(options);
    } catch (err) {
      if (fs.existsSync(marker)) throw err;
      // Shown as a warning on the job, so a rising rate is visible.
      const note = 'VS Code exited before the e2e tests started; retrying once';
      console.error(process.env.GITHUB_ACTIONS ? `::warning title=vscode-e2e retry::${note}` : `vscode-e2e: ${note}`);
      console.error('first attempt:', err);
      await runTests(options);
    }
  }
  try {
    await runEditorTests();
    await testChannel(root, packaged?.installed ?? extensionDevelopmentPath, options);
    if (packaged && process.env.IRON_E2E_REAL_DEV_CHANNEL === '1') {
      const folder = path.join(root, 'real-channel');
      fs.mkdirSync(folder);
      const launch = (phase: string) => runTests({
        ...options, extensionTestsPath: path.resolve(__dirname, './channel/real'),
        launchArgs: [folder, ...packaged.args, '--disable-workspace-trust'],
        extensionTestsEnv: { IRON_CHANNEL_TEST_PHASE: phase },
      });
      await launch('update');
      const builds = fs.readdirSync(path.dirname(packaged.installed)).filter(name => /^ironlanguage\.iron-lsp-.*dev\.\d+\.g/.test(name));
      if (builds.length !== 1) throw new Error('The development VSIX of the real dev release was not installed');
      await launch('reload');
    }
  } finally {
    fs.rmSync(root, { recursive: true, force: true });
  }
}

// TEMPORARY (#1975): after the normal run, test the candidate package of this
// platform as VS Code installs it, with the CLI of the real v8.0.0-alpha
// release first on PATH. The real dev release is not followed here: its
// packages still carry the old publisher until this change is on main.
async function candidate(): Promise<void> {
  const file = path.resolve(__dirname, '..', '..', 'test', 'candidate', `iron-lsp-${process.platform}-${process.arch}-8.0.0.vsix`);
  if (process.env.IRON_VSCODE_VSIX || !fs.existsSync(file)) return;
  const host = (process.platform === 'darwin' ? 'macos' : 'linux') + '-' + (process.arch === 'x64' ? 'x86_64' : 'arm64');
  const prefix = fs.mkdtempSync(path.join(os.tmpdir(), 'iron-release-'));
  const base = 'https://github.com/victorl2/iron-lang/releases/download/v8.0.0-alpha/';
  const sh = (command: string) => { const r = spawnSync('bash', ['-c', command], { stdio: 'inherit', cwd: prefix }); if (r.status !== 0) throw new Error(command); };
  sh(`curl -fsSL --retry 3 -O ${base}iron-8.0.0-alpha-${host}.tar.gz -O ${base}iron-rt-8.0.0-alpha-${host}.tar.gz`);
  sh(`tar -xzf iron-8.0.0-alpha-${host}.tar.gz && mkdir -p lib/iron/rt/${host} && tar -xzf iron-rt-8.0.0-alpha-${host}.tar.gz --strip-components=1 -C lib/iron/rt/${host} && bin/iron --version`);
  sh(`(sha256sum ${file} || shasum -a 256 ${file})`);
  process.env.PATH = path.join(prefix, 'bin') + path.delimiter + process.env.PATH;
  delete process.env.IRON_PATH;
  process.env.IRON_VSCODE_VSIX = file;
  process.env.IRON_E2E_EXPECT_IRON = '8.0.0-alpha';
  console.log('CANDIDATE PACKAGE RUN: ' + file);
  await main();
  console.log('CANDIDATE PACKAGE RUN PASSED: ' + file);
}

main().then(candidate).catch((err) => {
  // eslint-disable-next-line no-console
  console.error('vscode-e2e runTest failed:', err);
  process.exit(1);
});
