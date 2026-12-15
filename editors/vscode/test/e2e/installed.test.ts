// The checks that only mean something for a package VS Code installed
// (IRON_VSCODE_VSIX, see runTest.ts): the extension that answers is the
// installed one, it carries the version, target and pre-release flag of the
// VSIX, and it runs the server and standard library it bundles.
import * as assert from 'node:assert/strict';
import * as fs from 'node:fs';
import * as path from 'node:path';
import * as vscode from 'vscode';

suite('Installed package', () => {
  const vsix = process.env.IRON_E2E_INSTALLED_VSIX;
  const installed = process.env.IRON_VSCODE_EXTENSION_PATH ?? '';

  test('VS Code runs the installed package with its bundled server and standard library', async function () {
    if (!vsix) this.skip();
    const extension = vscode.extensions.getExtension('IronLanguage.iron-lsp')!;
    assert.equal(fs.realpathSync(extension.extensionPath), fs.realpathSync(installed));
    const pkg = extension.packageJSON;
    assert.match(pkg.version, /^\d+\.\d+\.\d+$/, 'a Marketplace package has a MAJOR.MINOR.PATCH version');
    assert.equal(pkg.publisher, 'IronLanguage', 'the Marketplace refuses a package of another publisher');
    // VS Code names the directory of a package installed from a file without its target.
    assert.ok([`ironlanguage.iron-lsp-${pkg.version}`, `ironlanguage.iron-lsp-${pkg.version}-${process.platform}-${process.arch}`]
      .includes(path.basename(installed)), installed);
    assert.equal(pkg.scripts, undefined);
    assert.equal(pkg.devDependencies, undefined);

    const doc = await vscode.workspace.openTextDocument(
      vscode.Uri.file(path.join(vscode.workspace.workspaceFolders![0].uri.fsPath, 'meter.iron')));
    await vscode.window.showTextDocument(doc);
    assert.equal(doc.languageId, 'iron');
    await extension.activate();
    assert.ok(extension.isActive);
    await vscode.commands.executeCommand('iron-lsp.diagnose');
    const report = vscode.window.activeTextEditor!.document.getText();
    const server = path.join(installed, 'server', 'bin', process.platform === 'win32' ? 'ironls.exe' : 'ironls');
    assert.ok(report.includes(server), report);
    assert.ok(report.includes('Extension version:   ' + pkg.version + '\n'), report);
    assert.match(report, /Channel:\s+release/);
    // The package is the one the Marketplace lists as Iron Language.
    assert.equal(extension.packageJSON.displayName, 'Iron Language');
    assert.ok(report.startsWith('Iron Diagnose Report\n'), report);
    // The standard library ironls analyzes against is the bundled one.
    assert.ok(fs.existsSync(path.join(installed, 'server', 'lib', 'stdlib', 'io.iron')));
    // IRON_E2E_EXPECT_IRON: the version of the release whose CLI is on PATH. The
    // extension must find that CLI and report the same version for the server.
    const expected = process.env.IRON_E2E_EXPECT_IRON;
    if (expected) {
      assert.ok(report.includes('Version reported:    ' + expected + '\n'), report);
      assert.ok(report.includes('Toolchain version:   ' + expected + '\n'), report);
      assert.ok(!report.includes('commits differ'), report);
    }
  });
});
