import * as assert from 'node:assert/strict';
import * as fs from 'node:fs/promises';
import * as path from 'node:path';
import * as vscode from 'vscode';

import { source } from '../workspace';

const command = vscode.commands.executeCommand;
// The limit of a wait for something the editor or ironls must do. It ends a
// hang: a hosted runner can be many times slower than a developer's machine,
// and that is not a failure (#1825, #1808).
const HANG_MS = 120_000;
async function until<T>(description: string, read: () => PromiseLike<T>, ok: (value: T) => boolean): Promise<T> {
  const start = Date.now();
  for (;;) {
    const value = await read();
    if (ok(value)) return value;
    if (Date.now() - start > HANG_MS) break;
    await new Promise(resolve => setTimeout(resolve, 125));
  }
  throw new Error(`hung: waited ${Math.round((Date.now() - start) / 1000)} s for ${description}`);
}

suite('Iron editor providers', () => {
  let dir: string;
  let doc: vscode.TextDocument;
  let uri: vscode.Uri;
  function pos(line: number, word: string): vscode.Position {
    const column = doc.lineAt(line).text.indexOf(word);
    assert.ok(column >= 0, word);
    return new vscode.Position(line, column);
  }
  suiteSetup(async () => {
    dir = vscode.workspace.workspaceFolders![0].uri.fsPath;
    uri = vscode.Uri.file(path.join(dir, 'meter.iron'));
    doc = await vscode.workspace.openTextDocument(uri);
    await vscode.window.showTextDocument(doc);
    await vscode.extensions.getExtension('IronLanguage.iron-lsp')!.activate();
  });

  test('navigation, references, highlights, symbols and rename', async () => {
    for (const [provider, at] of [
      ['Definition', pos(8, 'twice')], ['Declaration', pos(8, 'twice')],
      ['Implementation', pos(0, 'Meter')],
      ['Reference', pos(8, 'twice')],
    ] as const) {
      const locations = await command<unknown[]>('vscode.execute' + provider + 'Provider', uri, at);
      assert.ok(locations?.length, provider);
    }
    for (const at of [pos(7, 'reading'), pos(10, 'reading'), pos(13, 'arg.value')]) {
      const [link] = await command<vscode.LocationLink[]>('vscode.executeTypeDefinitionProvider', uri, at);
      assert.equal(link.targetUri.toString(), uri.toString());
      assert.equal(doc.getText(link.targetSelectionRange!), 'Reading');
    }
    // A primitive has no source declaration.
    assert.deepEqual(await command('vscode.executeTypeDefinitionProvider', uri, pos(4, 'input')), []);
    const highlights = await command<vscode.DocumentHighlight[]>('vscode.executeDocumentHighlights', uri, pos(3, 'input'));
    assert.ok(highlights.length);
    const outline = await command<vscode.DocumentSymbol[]>('vscode.executeDocumentSymbolProvider', uri);
    assert.ok(outline.some(s => s.name === 'Reading'));
    const symbols = await command<vscode.SymbolInformation[]>('vscode.executeWorkspaceSymbolProvider', 'Reading');
    assert.ok(symbols.some(s => s.name === 'Reading'));
    const prepare = await command<{ range: vscode.Range }>('vscode.prepareRename', uri, pos(8, 'twice'));
    assert.equal(doc.getText(prepare.range), 'twice');
    const edits = await command<vscode.WorkspaceEdit>('vscode.executeDocumentRenameProvider', uri, pos(8, 'twice'), 'double_it');
    assert.ok(edits.get(uri).length >= 2);
  });

  test('indexes workspace folders and applies the owning folder formatting options', async () => {
    const second = vscode.workspace.workspaceFolders![1];
    const find = () => command<vscode.SymbolInformation[]>('vscode.executeWorkspaceSymbolProvider', 'second_folder_symbol');
    const [symbol] = await until('symbol in second folder', find, items => items.length === 1);
    const other = vscode.Uri.joinPath(second.uri, 'another.iron');
    assert.equal(symbol.location.uri.toString(), other.toString());
    const secondDoc = await vscode.workspace.openTextDocument(other);
    const edits = await command<vscode.TextEdit[]>('vscode.executeFormatDocumentProvider', other,
      { insertSpaces: true, tabSize: 4 });
    const formatted = new vscode.WorkspaceEdit();
    formatted.set(other, edits);
    assert.ok(await vscode.workspace.applyEdit(formatted));
    assert.equal(secondDoc.lineAt(1).text, '  println(2)');
    assert.ok(vscode.workspace.updateWorkspaceFolders(1, 1));
    try {
      await until('removed folder leaves workspace symbols', find, items => items.length === 0);
    } finally {
      assert.ok(vscode.workspace.updateWorkspaceFolders(1, 0, { uri: second.uri, name: second.name }));
      await until('added folder returns to workspace symbols', find, items => items.length === 1);
    }
  });

  test('hover, signature help and completion resolve', async () => {
    const hover = await command<vscode.Hover[]>('vscode.executeHoverProvider', uri, pos(8, 'twice'));
    assert.ok(hover.some(h => h.contents.some(c => typeof c === 'string' ? c.includes('twice') : c.value.includes('twice'))));
    const sig = await command<vscode.SignatureHelp>('vscode.executeSignatureHelpProvider', uri, pos(8, 'reading'), '(');
    assert.match(sig.signatures[0].label, /input/);
    const completions = await command<vscode.CompletionList>('vscode.executeCompletionItemProvider', uri, pos(8, 'twice').translate(0, 3), undefined, 20);
    const item = completions.items.find(i => i.label === 'twice');
    assert.ok(item, 'twice completion');
    assert.ok(item.documentation, 'resolved documentation');
  });

  test('full semantic tokens, folding, selection and live inlay hint settings', async () => {
    const tokens = await command<vscode.SemanticTokens>('vscode.provideDocumentSemanticTokens', uri);
    assert.ok(tokens.data.length >= 5);
    const functionName = pos(3, 'twice');
    const rangeTokens = await command<vscode.SemanticTokens>('vscode.provideDocumentRangeSemanticTokens',
      uri, new vscode.Range(functionName, functionName.translate(0, 5)));
    assert.deepEqual([...rangeTokens.data].slice(0, 3), [3, functionName.character, 5]);
    const changed = await vscode.window.showTextDocument(doc);
    const at = doc.lineAt(3).range.start;
    assert.ok(await changed.edit(edit => edit.insert(at, '\n')));
    try {
      const after = await command<vscode.SemanticTokens>('vscode.provideDocumentSemanticTokens', uri);
      assert.notDeepEqual([...after.data], [...tokens.data]);
    } finally {
      await changed.edit(edit => edit.delete(new vscode.Range(at, at.translate(1, 0))));
    }
    const legend = await command<vscode.SemanticTokensLegend>('vscode.provideDocumentSemanticTokensLegend', uri);
    assert.ok(legend.tokenModifiers.includes('readonly'));
    assert.ok(legend.tokenTypes.includes('enumMember'));
    const folds = await command<vscode.FoldingRange[]>('vscode.executeFoldingRangeProvider', uri);
    assert.ok(folds.some(f => f.start === 6));
    const selection = await command<vscode.SelectionRange[]>('vscode.executeSelectionRangeProvider', uri, [pos(8, 'twice')]);
    assert.ok(selection[0]?.parent);
    const range = new vscode.Range(doc.positionAt(0), doc.positionAt(source.length));
    const hints = () => command<vscode.InlayHint[]>('vscode.executeInlayHintProvider', uri, range);
    assert.ok((await hints()).some(h => h.kind === vscode.InlayHintKind.Type));
    const cfg = vscode.workspace.getConfiguration('iron.inlayHints');
    try {
      await cfg.update('bindingTypes', false, vscode.ConfigurationTarget.Workspace);
      await until('binding hints off', hints, all => all.length > 0 && all.every(h => h.kind !== vscode.InlayHintKind.Type));
    } finally {
      await cfg.update('bindingTypes', undefined, vscode.ConfigurationTarget.Workspace);
    }
  });

  test('call hierarchy groups recursion and methods by declaration', async () => {
    const file = vscode.Uri.file(path.join(dir, 'calls.iron'));
    await fs.writeFile(file.fsPath, [
      'object A { pub readonly func ping() {} }',
      'object B { pub readonly func ping() {} }',
      'func recurse(a: A) {',
      '  a.ping()',
      '  recurse(a)',
      '}',
      'func other(b: B) { b.ping() }',
    ].join('\n'));
    await vscode.window.showTextDocument(await vscode.workspace.openTextDocument(file));
    const [caller] = await command<vscode.CallHierarchyItem[]>('vscode.prepareCallHierarchy', file, new vscode.Position(2, 6));
    const calls = await command<vscode.CallHierarchyOutgoingCall[]>('vscode.provideOutgoingCalls', caller);
    assert.deepEqual(calls.map(c => c.to.name).sort(), ['ping', 'recurse']);
    const method = calls.find(c => c.to.name === 'ping')!;
    assert.equal(method.to.selectionRange.start.line, 0);
    const incoming = await command<vscode.CallHierarchyIncomingCall[]>('vscode.provideIncomingCalls', method.to);
    assert.deepEqual(incoming.map(c => c.from.name), ['recurse']);
    assert.equal(incoming[0].fromRanges[0].start.line, 3);
  });

  test('type hierarchy in both directions', async () => {
    const [obj] = await command<vscode.TypeHierarchyItem[]>('vscode.prepareTypeHierarchy', uri, pos(1, 'Reading'));
    assert.equal(obj.name, 'Reading');
    const supers = await command<vscode.TypeHierarchyItem[]>('vscode.provideSupertypes', obj);
    assert.ok(supers.some(s => s.name === 'Meter'));
    const [iface] = await command<vscode.TypeHierarchyItem[]>('vscode.prepareTypeHierarchy', uri, pos(0, 'Meter'));
    for (const parent of [iface, supers.find(s => s.name === 'Meter')!]) {
      const children = await command<vscode.TypeHierarchyItem[]>('vscode.provideSubtypes', parent);
      assert.ok(children.some(c => c.name === 'Reading' && c.uri.toString() === uri.toString()));
    }
    const subs = await command<vscode.TypeHierarchyItem[]>('vscode.provideSubtypes', obj);
    assert.ok(subs.some(s => s.name.includes('doubled')), JSON.stringify(subs));

  });

  test('workspace diagnostics, source watcher, document diagnostics and quick fix resolve', async () => {
    const file = vscode.Uri.file(path.join(dir, 'closed.iron'));
    const errors = async () => vscode.languages.getDiagnostics(file).filter(d => d.severity === vscode.DiagnosticSeverity.Error);
    await until('unopened file error', errors, ds => ds.length > 0);
    await fs.writeFile(file.fsPath, 'func check_closed() {}\n');
    await until('fixed unopened file clears Problems', errors, ds => ds.length === 0);
    await fs.writeFile(file.fsPath, 'func check_closed() { println(new_missing) }\n');
    await until('external edit updates Problems', errors, ds => ds.some(d => d.message.includes('new_missing')));
    await fs.unlink(file.fsPath);
    await until('deleted unopened file clears Problems', errors, ds => ds.length === 0);
    const lookup = () => command<vscode.SymbolInformation[]>('vscode.executeWorkspaceSymbolProvider', 'obsolete_name');
    assert.ok((await lookup()).some(s => s.name === 'obsolete_name'));
    await fs.unlink(path.join(dir, 'obsolete.iron'));
    await until('source watcher evicts deleted symbol', lookup, symbols => !symbols.some(s => s.name === 'obsolete_name'));
    await fs.writeFile(file.fsPath, 'func check_closed() {\n  prinln("hi")\n}\n');
    await vscode.window.showTextDocument(await vscode.workspace.openTextDocument(file));
    await until('opened file typo', errors, ds => ds.some(d => d.message.includes('prinln')));
    const fixes = await command<vscode.CodeAction[]>('vscode.executeCodeActionProvider', file,
      new vscode.Range(1, 0, 1, 14), 'quickfix', 8);
    assert.ok(fixes.some(f => f.edit?.get(file).some(e => e.newText === 'println')));
  });

  test('formatting, range, closing brace and manifest reload', async () => {
    const file = vscode.Uri.file(path.join(dir, 'format.iron'));
    await fs.writeFile(file.fsPath, 'func alpha() {\n val a=1\n}\n');
    await vscode.window.showTextDocument(await vscode.workspace.openTextDocument(file));
    const options = { tabSize: 4, insertSpaces: true };
    const range = new vscode.Range(0, 0, 2, 1);
    const edits = () => command<vscode.TextEdit[]>('vscode.executeFormatDocumentProvider', file, options);
    const original = await vscode.workspace.openTextDocument(file);
    async function formatted(): Promise<string> {
      const changes = await edits();
      let text = original.getText();
      for (const e of changes.sort((a, b) => b.range.start.compareTo(a.range.start))) {
        text = text.slice(0, original.offsetAt(e.range.start)) + e.newText + text.slice(original.offsetAt(e.range.end));
      }
      return text;
    }
    assert.match(await formatted(), /\n    val/);
    assert.ok((await command<vscode.TextEdit[]>('vscode.executeFormatRangeProvider', file, range, options)).length);
    assert.ok((await command<vscode.TextEdit[]>('vscode.executeFormatOnTypeProvider', file, new vscode.Position(2, 0), '}', options)).length);
    const manifest = path.join(dir, 'iron.toml');
    await fs.writeFile(manifest, '[fmt]\nindent_width = 2\n');
    try {
      await until('manifest watcher', formatted, text => text.includes('\n  val'));
    } finally {
      await fs.unlink(manifest);
    }
  });

  test('incremental edits, save and close use the current document version', async () => {
    const file = vscode.Uri.file(path.join(dir, 'incremental.iron'));
    const initial = 'func incremental() { println(missing_value) }\n';
    await fs.writeFile(file.fsPath, initial);
    const document = await vscode.workspace.openTextDocument(file);
    const editor = await vscode.window.showTextDocument(document);
    const diagnostics = async () => vscode.languages.getDiagnostics(file);
    await until('initial error', diagnostics, ds => ds.some(d => d.message.includes('missing_value')));
    const start = document.positionAt(initial.indexOf('missing_value'));
    assert.ok(await editor.edit(builder => builder.replace(new vscode.Range(start, start.translate(0, 13)), '42')));
    await until('incremental correction', diagnostics, ds => ds.every(d => !d.message.includes('missing_value')));
    assert.ok(await document.save());
    await command('workbench.action.closeActiveEditor');
    assert.ok((await fs.readFile(file.fsPath, 'utf8')).includes('println(42)'));
  });

  test('organize imports resolves a workspace edit', async () => {
    const file = vscode.Uri.file(path.join(dir, 'imports.iron'));
    await fs.writeFile(file.fsPath, 'import math\nimport io\nimport io\n\nfunc sample() {}\n');
    await vscode.window.showTextDocument(await vscode.workspace.openTextDocument(file));
    const links = await command<vscode.DocumentLink[]>('vscode.executeLinkProvider', file);
    assert.ok(links.some(l => l.target?.path.endsWith('/stdlib/math.iron') &&
      l.range.start.line === 0 && l.range.start.character === 7));
    const actions = await command<vscode.CodeAction[]>('vscode.executeCodeActionProvider',
      file, new vscode.Range(0, 0, 2, 9), 'source.organizeImports', 1);
    const edit = actions.find(a => a.edit)?.edit;
    assert.deepEqual(edit?.entries().map(([target]) => target.toString()), [file.toString()]);
    assert.match(edit!.get(file)[0].newText, /import io\nimport math/);
  });

  test("a hand-written error propagation is rewritten with 'try'", async () => {
    const file = vscode.Uri.file(path.join(dir, 'propagate.iron'));
    await fs.writeFile(file.fsPath, [
      'func num(n: Int) -> Result[Int, String] {',
      '    return Result.Ok(n)',
      '}',
      'func twice(k: Int) -> Result[Int, String] {',
      '    var n = 0',
      '    match num(k) {',
      '        Result.Ok(v) -> { n = v }',
      '        Result.Err(e) -> { return Result.Err(e) }',
      '    }',
      '    return Result.Ok(n * 2)',
      '}',
      '',
    ].join('\n'));
    const document = await vscode.workspace.openTextDocument(file);
    await vscode.window.showTextDocument(document);
    const at = new vscode.Range(5, 4, 5, 4);
    for (const kind of ['refactor.rewrite', 'quickfix']) {
      const actions = await command<vscode.CodeAction[]>('vscode.executeCodeActionProvider', file, at, kind, 8);
      const rewrite = actions.find(a => a.title === "Rewrite with 'try'");
      assert.ok(rewrite, kind);
      const [edit] = rewrite.edit!.get(file);
      assert.equal(edit.newText, 'n = try num(k)');
      assert.deepEqual([edit.range.start.line, edit.range.start.character, edit.range.end.line, edit.range.end.character],
        [5, 4, 8, 5]);
    }
    const keywords = await command<vscode.CompletionList>('vscode.executeCompletionItemProvider', file,
      new vscode.Position(4, 12));
    assert.ok(keywords.items.some(i => i.label === 'try' && i.kind === vscode.CompletionItemKind.Keyword));
  });

  test('restart, output, diagnose, main lenses and borrow commands', async () => {
    await command('iron-lsp.showOutput');
    await command('iron-lsp.restartServer');
    await command('iron-lsp.diagnose');
    const report = vscode.window.activeTextEditor!.document.getText();
    assert.ok(report.startsWith('Iron Diagnose Report\n====================\n'), report);
    assert.match(report, /Status:\s+running/);
    assert.match(report, /Status bar:\s+Iron [\w.+-]+: Running/);
    if (process.env.IRON_VSCODE_EXTENSION_PATH) {
      assert.ok(report.includes(path.join(process.env.IRON_VSCODE_EXTENSION_PATH, 'server', 'bin', 'ironls')));
    }
    const editor = await vscode.window.showTextDocument(doc);
    const lenses = await command<vscode.CodeLens[]>('vscode.executeCodeLensProvider', uri);
    assert.deepEqual(lenses.filter(l => l.range.start.line === 6).map(l => l.command?.command).sort(), ['iron.debugFile','iron.runFile']);
    const summary = await command('iron.borrowWhySummary', uri.toString(), 'twice');
    assert.ok(summary);
    editor.selection = new vscode.Selection(pos(8, 'twice'), pos(8, 'twice'));
    await command('iron-lsp.explainBorrow');
    assert.equal(vscode.window.activeTextEditor?.document.languageId, 'json');
    assert.equal(JSON.parse(vscode.window.activeTextEditor!.document.getText()).function, 'main');
  });

  test('recovers from missing and incompatible executables after changing settings', async function () {
    if (process.platform === 'win32') this.skip(); // POSIX executable fixture
    const cfg = vscode.workspace.getConfiguration();
    const setting = 'iron.languageServer.path';
    const cli = 'iron.debug.ironPath';
    const previousServer = cfg.inspect<string>(setting)?.workspaceValue;
    const previousCli = cfg.inspect<string>(cli)?.workspaceValue;
    const wrong = path.join(dir, 'wrong-version');
    await fs.writeFile(wrong, '#!/bin/sh\necho ironls 1.0.0\n', { mode: 0o755 });
    const report = async () => {
      await command('iron-lsp.diagnose');
      return vscode.window.activeTextEditor?.document.getText() ?? '';
    };
    try {
      for (const file of [path.join(dir, 'missing'), wrong]) {
        await cfg.update(setting, file, vscode.ConfigurationTarget.Workspace);
        await until('server refused', report, text => /Status bar:\s+Iron: Unavailable/.test(text) &&
          (file === wrong ? text.includes(wrong) : text.includes('NOT FOUND')));
        await cfg.update(cli, file, vscode.ConfigurationTarget.Workspace);
        assert.deepEqual(await vscode.tasks.fetchTasks({ type: 'iron' }), []);
      }
    } finally {
      await cfg.update(cli, previousCli, vscode.ConfigurationTarget.Workspace);
      await cfg.update(setting, previousServer, vscode.ConfigurationTarget.Workspace);
    }
    await until('server recovered', report, text => /Status bar:\s+Iron [\w.+-]+: Running/.test(text));
  });

  test('build, check and test tasks, compiler error in Problems', async () => {
    const tasks = await vscode.tasks.fetchTasks({ type: 'iron' });
    const folderTasks = (folder: vscode.WorkspaceFolder) => tasks.filter(t =>
      t.scope && typeof t.scope !== 'number' && t.scope.uri.toString() === folder.uri.toString());
    for (const folder of vscode.workspace.workspaceFolders!) {
      assert.deepEqual(folderTasks(folder).map(t => t.definition.command).sort(), ['build', 'check', 'test']);
    }
    const file = vscode.Uri.file(path.join(dir, 'task.iron'));
    await fs.writeFile(file.fsPath, 'func task_error() {\n  println(not_declared)\n}\n');
    await vscode.window.showTextDocument(await vscode.workspace.openTextDocument(file));
    const check = folderTasks(vscode.workspace.getWorkspaceFolder(file)!).find(t => t.definition.command === 'check')!;
    await vscode.tasks.executeTask(check);
    const diags = await until('task problem matcher', async () => vscode.languages.getDiagnostics(file),
      ds => ds.some(d => d.source === 'iron task'));
    assert.ok(diags.some(d => d.source === 'iron task' && d.range.start.line === 1 && d.message.includes('not_declared')));
  });
});
