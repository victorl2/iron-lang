import * as assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import * as fs from 'node:fs';
import * as http from 'node:http';
import * as path from 'node:path';
import { AddressInfo } from 'node:net';
import * as vscode from 'vscode';

export async function run(): Promise<void> {
  const dir = process.env.IRON_CHANNEL_TEST_ASSETS!;
  const manifest = JSON.parse(fs.readFileSync(path.join(dir, 'manifest.json'), 'utf8'));
  const cfg = vscode.workspace.getConfiguration('iron');
  const set = (key: string, value: unknown) => cfg.update(key, value, vscode.ConfigurationTarget.Global);
  const cmd = vscode.commands.executeCommand;
  const check = () => cmd<string>('iron.checkForUpdates');
  const diagnose = async () => {
    await cmd('iron-lsp.diagnose');
    return vscode.window.activeTextEditor!.document.getText();
  };
  await vscode.extensions.getExtension('IronLanguage.iron-lsp')!.activate();
  if (process.env.IRON_CHANNEL_TEST_PHASE === 'reload') {
    const report = await diagnose();
    assert.ok(report.includes('Version reported:    ' + manifest.version), report);
    assert.ok(report.includes('Toolchain version:   ' + manifest.version), report);
    assert.match(report, /Channel:\s+dev/);
    const tasks = await vscode.tasks.fetchTasks({ type: 'iron' });
    assert.equal(tasks.length, 3);
    const execution = tasks[0].execution as vscode.ProcessExecution;
    assert.match(execution.process, /globalStorage.*toolchains.*bin[/\\]iron$/);
    assert.match(execution.options!.env!.HOME, /globalStorage.*home$/);
    await set('debug.ironPath', process.env.IRON_CHANNEL_TEST_SERVER);
    assert.ok((await diagnose()).includes('Toolchain path:      ' + process.env.IRON_CHANNEL_TEST_SERVER));
    console.log('Development channel: reloaded installed VSIX, matching private CLI and tasks, explicit CLI override');
    return;
  }

  let payload: object | undefined;
  let hits = 0;
  const downloads: string[] = [];
  // Asset name -> file served under that name instead of the fixture's own.
  let substitute: Record<string, string> = {};
  const web = http.createServer((req, res) => {
    const name = req.url!.slice(1);
    if (name === 'manifest.json') {
      hits++;
      if (!payload) { res.writeHead(404).end(); return; }
      res.end(JSON.stringify(payload));
    } else {
      downloads.push(name);
      if (substitute[name]) res.end(fs.readFileSync(path.join(dir, substitute[name])));
      else if (manifest.assets.some((a: { name: string }) => a.name === name)) res.end(fs.readFileSync(path.join(dir, name)));
      else res.writeHead(404).end();
    }
  });
  await new Promise<void>(resolve => web.listen(0, '127.0.0.1', resolve));
  try {
    await set('developmentManifestUrl', 'http://127.0.0.1:' + (web.address() as AddressInfo).port + '/manifest.json');
    await set('autoUpdate', true);
    await set('channel', 'dev');
    for (let i = 0; i < 100 && !hits; i++) await new Promise(resolve => setTimeout(resolve, 25));
    assert.equal(hits, 1, 'channel activation checks once');
    assert.match(await check(), /HTTP 404/);
    const older = { ...manifest, version: '6.0.0-alpha.dev.8+g11111111', commit: '1'.repeat(40) };
    payload = older;
    assert.match(await check(), /older/);
    payload = { ...older, version: older.version.replace('.8+', '.9+') };
    assert.match(await check(), /up to date/);
    payload = { ...manifest, assets: [] };
    assert.match(await check(), /No development asset/);
    assert.deepEqual(downloads, []);
    payload = { ...manifest, assets: manifest.assets.map((a: object) => ({ ...a, sha256: '0'.repeat(64) })) };
    assert.match(await check(), /SHA-256 mismatch/);
    assert.equal(downloads.length, 1);
    assert.match(await diagnose(), /Version reported:\s+6.0.0-alpha.dev.9\+g11111111/);

    await set('languageServer.path', process.env.IRON_CHANNEL_TEST_SERVER);
    await cmd('iron-lsp.restartServer');
    assert.match(await check(), /replacement is disabled/);
    assert.equal(downloads.length, 1);
    await set('languageServer.path', undefined);
    await cmd('iron-lsp.restartServer');
    await set('manageToolchain', true);
    // A corrupt runtime after the VSIX has verified must still abort installation.
    payload = { ...manifest, assets: manifest.assets.map((a: { name: string }) =>
      a.name.startsWith('iron-rt-') ? { ...a, sha256: '0'.repeat(64) } : a) };
    assert.match(await check(), /SHA-256 mismatch for iron-rt/);
    // A VSIX of another publisher, with its true size and checksum, so only
    // the identity check can refuse it.
    const vsix = manifest.assets.find((a: { name: string }) => /^iron-lsp-.*\.vsix$/.test(a.name)).name;
    const other = fs.readFileSync(path.join(dir, process.env.IRON_CHANNEL_TEST_OTHER_VSIX!));
    substitute = { [vsix]: process.env.IRON_CHANNEL_TEST_OTHER_VSIX! };
    payload = { ...manifest, assets: manifest.assets.map((a: { name: string }) => a.name === vsix
      ? { ...a, size: other.length, sha256: createHash('sha256').update(other).digest('hex') } : a) };
    const literal = (text: string) => new RegExp(text.replace(/[.*+?^${}()|[\]\\]/g, '\\$&'));
    const running = vscode.extensions.getExtension('IronLanguage.iron-lsp')!.id;
    assert.match(await check(), literal('Development update failed: ' + vsix + ' is the extension ' +
      process.env.IRON_CHANNEL_TEST_OTHER_PUBLISHER + '.iron-lsp, not ' + running + '. Not installed.'));
    substitute = {};
    payload = manifest;
    assert.match(await check(), /Installed development VSIX/);
    assert.match(await check(), /ready|Reload/);
    payload = older;
    assert.match(await check(), /older/);
    await set('developmentManifestUrl', 'http://127.0.0.1:1/manifest.json');
    assert.match(await check(), /Development update failed/);
    console.log('Development channel: activation, missing, older, same, wrong platform, corrupt VSIX/runtime, VSIX of another publisher, explicit server, verified installation');
  } finally {
    await new Promise<void>(resolve => web.close(() => resolve()));
  }
}
