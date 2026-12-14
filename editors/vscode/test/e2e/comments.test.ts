// Iron's line comment is `//` (manual 1.2: one comment form, no block
// comments). Toggle Line Comment must write `//`.
import * as assert from 'node:assert';
import * as vscode from 'vscode';

// The limit of a wait for something the editor must do: it ends a hang, and
// a slow runner does not reach it (#1825).
const HANG_MS = 60_000;

async function waitFor(cond: () => boolean, ms: number): Promise<boolean> {
  const deadline = Date.now() + ms;
  while (!cond() && Date.now() < deadline) {
    await new Promise((resolve) => setTimeout(resolve, 10));
  }
  return cond();
}

async function toggleAndCheck(doc: vscode.TextDocument, expected: string): Promise<void> {
  // The command edits the active editor. Right after opening, another
  // editor can still have focus and the command then changes nothing.
  await vscode.window.showTextDocument(doc);
  await waitFor(() => vscode.window.activeTextEditor?.document === doc, HANG_MS);
  const version = doc.version;
  // The workbench can acknowledge the command before the extension host
  // receives the edit, so wait for the new revision. If none arrives the
  // command found no editor: send it once more.
  for (let attempt = 0; attempt < 2 && doc.version === version; attempt++) {
    await vscode.commands.executeCommand('editor.action.commentLine');
    await waitFor(() => doc.version !== version, HANG_MS);
  }
  assert.strictEqual(doc.lineAt(0).text, expected);
}

suite('iron-lsp e2e: language configuration', () => {
  test('entry point snippet inserts an Iron declaration', async () => {
    const doc = await vscode.workspace.openTextDocument({ language: 'iron', content: '' });
    await vscode.window.showTextDocument(doc);
    try {
      await vscode.commands.executeCommand('editor.action.insertSnippet', { langId: 'iron', name: 'Entry point' });
      assert.ok(await waitFor(() => /^func main\(\) \{\n\s*\n\}$/.test(doc.getText()), HANG_MS));
    } finally {
      await vscode.commands.executeCommand('workbench.action.revertAndCloseActiveEditor');
    }
  });
  test('Toggle Line Comment writes //', async function () {
    this.timeout(600_000);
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
