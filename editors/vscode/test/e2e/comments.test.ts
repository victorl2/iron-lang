// Iron's line comment is `//` (manual 1.2: one comment form, no block
// comments). Toggle Line Comment must write `//`.
import * as assert from 'node:assert';
import * as vscode from 'vscode';

async function toggleAndCheck(doc: vscode.TextDocument, expected: string): Promise<void> {
  const version = doc.version;
  await vscode.commands.executeCommand('editor.action.commentLine');
  // The workbench can acknowledge the command before the extension host
  // receives the edit. Issue each toggle once and wait for that revision.
  const deadline = Date.now() + 5_000;
  while (doc.version === version && Date.now() < deadline) {
    await new Promise((resolve) => setTimeout(resolve, 10));
  }
  assert.strictEqual(doc.lineAt(0).text, expected);
}

suite('iron-lsp e2e: language configuration', () => {
  test('Toggle Line Comment writes //', async function () {
    this.timeout(30_000);
    const doc = await vscode.workspace.openTextDocument({ language: 'iron', content: 'val x = 1\n' });
    const editor = await vscode.window.showTextDocument(doc);
    editor.selection = new vscode.Selection(0, 0, 0, 0);
    try {
      await toggleAndCheck(doc, '// val x = 1');
      await toggleAndCheck(doc, 'val x = 1');
    } finally {
      await vscode.commands.executeCommand('workbench.action.revertAndCloseActiveEditor');
    }
  });
});
