// The development channel against the real `dev` release on GitHub, from an
// installed release package (IRON_VSCODE_VSIX with IRON_E2E_REAL_DEV_CHANNEL=1).
// It needs the network, so it never runs by default. It answers what the
// fixture cannot: that a Marketplace-numbered package (8.0.0) accepts the
// development build, whose version is lower in SemVer (8.0.0-alpha.dev.N),
// that VS Code keeps it after a restart, and that the real toolchain archives
// unpack and verify.
import * as assert from 'node:assert/strict';
import * as vscode from 'vscode';

export async function run(): Promise<void> {
  const cfg = vscode.workspace.getConfiguration('iron');
  const set = (key: string, value: unknown) => cfg.update(key, value, vscode.ConfigurationTarget.Global);
  const extension = vscode.extensions.getExtension('IronLanguage.iron-lsp')!;
  await extension.activate();
  const diagnose = async () => {
    await vscode.commands.executeCommand('iron-lsp.diagnose');
    return vscode.window.activeTextEditor!.document.getText();
  };
  const development = /^\d+\.\d+\.\d+(-[0-9A-Za-z]+)?[.-]dev\.\d+\.g[0-9a-f]{7,}$/;
  if (process.env.IRON_CHANNEL_TEST_PHASE === 'reload') {
    assert.match(extension.packageJSON.version, development, 'VS Code kept the development build');
    const report = await diagnose();
    const server = /Version reported:\s+(\S+)/.exec(report)?.[1];
    assert.equal(server?.replace('+g', '.g'), extension.packageJSON.version, report);
    assert.ok(report.includes('Toolchain version:   ' + server + '\n'), report);
    assert.match(report, /Toolchain path:\s+\S*globalStorage\S*toolchains\S*bin[/\\]iron(\.exe)?\n/, report);
    assert.match(report, /Channel:\s+dev/);
    assert.ok(!report.includes('commits differ'), report);
    console.log('Real development channel: restarted on ' + server + ' with its managed toolchain');
    return;
  }
  assert.match(extension.packageJSON.version, /^\d+\.\d+\.\d+$/, 'starts from a release package');
  await set('debug.ironPath', undefined);
  await set('developmentManifestUrl', undefined);
  await set('autoUpdate', true);
  await set('manageToolchain', true);
  await set('channel', 'dev');
  let message = '';
  for (let attempt = 0; attempt < 3 && !/Installed development VSIX|Reload the window/.test(message); attempt++) {
    message = await vscode.commands.executeCommand<string>('iron.checkForUpdates');
    console.log('Real development channel: ' + message);
  }
  assert.match(message, /Installed development VSIX|Reload the window/);
}
