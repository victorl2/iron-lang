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
import { runTests } from '@vscode/test-electron';

// VS Code 1.110+ renamed the macOS bundle executable from Electron to Code,
// while @vscode/test-electron still resolves the old path. Pin the last
// compatible release line until microsoft/vscode-test#349 is fixed upstream.
const VSCODE_TEST_VERSION = '1.109.5';

async function main(): Promise<void> {
  // __dirname at runtime = editors/vscode/out/test
  // extensionDevelopmentPath = editors/vscode (contains package.json + dist/)
  const extensionDevelopmentPath = process.env.IRON_VSCODE_EXTENSION_PATH ?? path.resolve(__dirname, '..', '..');
  // extensionTestsPath = editors/vscode/out/test/e2e/index.js (compiled by tsc)
  const extensionTestsPath = path.resolve(__dirname, './e2e/index');

  const root = fs.mkdtempSync(path.join(os.tmpdir(), 'iron-editor-'));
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
  const launchArgs = [workspaceFile, '--disable-extensions', '--disable-workspace-trust'];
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
    extensionTestsEnv: { IRON_E2E_STARTED_MARKER: marker },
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
    await testChannel(root, extensionDevelopmentPath, options);
  } finally {
    fs.rmSync(root, { recursive: true, force: true });
  }
}

main().catch((err) => {
  // eslint-disable-next-line no-console
  console.error('vscode-e2e runTest failed:', err);
  process.exit(1);
});
