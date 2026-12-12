import * as vscode from 'vscode';
import * as path from 'node:path';
import { Build, probe, sameCommit } from './version';
import { channel, registerUpdates } from './updates';
import { matchingCli } from './toolchain';
import { CodeActionResolveRequest, LanguageClient, State, TransportKind } from 'vscode-languageclient/node';
import { checkedVersion, findTool, selectManagedCli } from './server';
import { runDiagnose } from './diagnose';
import { registerDebugger } from './debug';
import { registerTasks } from './tasks';
import { logEvent } from './log';

let client: LanguageClient | undefined;
let pending = Promise.resolve();
let deactivating = false;

export async function activate(context: vscode.ExtensionContext): Promise<void> {
  deactivating = false;
  const output = vscode.window.createOutputChannel('Iron Language Server');
  let trace: vscode.OutputChannel | undefined;
  const status = vscode.window.createStatusBarItem('iron.languageServer', vscode.StatusBarAlignment.Left);
  status.name = 'Iron Language Server';
  status.command = 'iron-lsp.showOutput';
  status.tooltip = 'Show Iron Language Server output';
  status.show();
  context.subscriptions.push(status, output);
  registerDebugger(context, output);
  registerTasks(context);

  const { version, ironLspCompatibleIronlsRange: range } = context.extension.packageJSON;
  let serverPath: string | undefined;
  const binary = process.platform === 'win32' ? 'ironls.exe' : 'ironls';
  const bundled = context.asAbsolutePath(path.join('server', 'bin', binary));
  let server: Build | undefined;
  let cli: string | undefined;
  let tool: Build | undefined;
  let state = 'Starting';
  let warned = '';
  let offeredToolchain = false;
  function refresh(): void {
    const cfg = vscode.workspace.getConfiguration('iron');
    const managed = server && channel() === 'dev' && cfg.get('manageToolchain')
      ? matchingCli(context.globalStorageUri.fsPath, server) : undefined;
    selectManagedCli(managed, context.globalStorageUri.fsPath);
    cli = findTool('iron', undefined, true);
    tool = cli ? probe(cli, 'iron') : undefined;
    const commits = server?.commit && tool?.commit && !sameCommit(server.commit, tool.commit)
      ? server.commit + ' / ' + tool.commit : '';
    const offer = !offeredToolchain && server && channel() === 'dev' && !cfg.get('manageToolchain') &&
      !cfg.get<string>('debug.ironPath')?.trim() && (!tool || Boolean(commits));
    if (offer) {
      offeredToolchain = true;
      const message = commits ? 'Iron server and toolchain commits differ: ' + commits
        : 'Install the matching Iron development toolchain for tasks, Run and Debug?';
      const action = 'Manage Matching Toolchain';
      const choice = commits ? vscode.window.showWarningMessage(message, action) : vscode.window.showInformationMessage(message, action);
      void choice.then(async answer => {
        if (answer !== action || channel() !== 'dev' || cfg.get<string>('debug.ironPath')?.trim()) return;
        await cfg.update('manageToolchain', true, vscode.ConfigurationTarget.Global);
        await vscode.commands.executeCommand('iron.checkForUpdates');
      });
      if (commits) output.appendLine(message);
    } else if (commits && commits !== warned) {
      const warning = 'Iron server and toolchain commits differ: ' + commits;
      output.appendLine(warning);
      void vscode.window.showWarningMessage(warning);
    }
    warned = commits;
    update(state);
  }
  function update(current: string): void {
    state = current;
    status.text = `Iron${server ? ' ' + server.version : ''}: ${state} | ${channel()} | CLI ${tool?.version ?? 'unavailable'}`;
    status.tooltip = `Server: ${serverPath ?? 'unavailable'}\nToolchain: ${cli ?? 'unavailable'}\nChannel: ${channel()}` +
      (vscode.workspace.getConfiguration('iron').get<string>('languageServer.path')?.trim()
        ? '\nServer replacement disabled by iron.languageServer.path.' : '');
  }

  async function start(): Promise<void> {
    if (client) await client.dispose();
    client = undefined;
    if (deactivating) return;
    server = undefined;
    update('Starting');
    serverPath = findTool('ironls', bundled);
    server = serverPath ? checkedVersion(serverPath, 'ironls', range) : undefined;
    refresh();
    if (!serverPath || !server) {
      update('Unavailable');
      logEvent(output, 'error', serverPath ? 'ironls.version_mismatch' : 'ironls.not_found', { path: serverPath, range });
      return;
    }
    const cfg = vscode.workspace.getConfiguration('iron');
    if (cfg.get('languageServer.trace.server') !== 'off' && !trace) {
      trace = vscode.window.createOutputChannel('Iron Language Server (trace)');
      context.subscriptions.push(trace);
    }
    const actionDocuments = new WeakMap<vscode.CodeAction, vscode.TextDocument>();
    const session: LanguageClient = new LanguageClient('iron.languageServer', 'Iron Language Server',
      { command: serverPath, transport: TransportKind.stdio },
      {
        documentSelector: [{ scheme: 'file', language: 'iron' }],
        // ironls dynamically registers **/*.iron and **/iron.toml on initialized.
        middleware: {
          async provideCodeActions(document, range, context, token, next) {
            const actions = await next(document, range, context, token);
            for (const action of actions ?? []) {
              if (action instanceof vscode.CodeAction) actionDocuments.set(action, document);
            }
            return actions;
          },
          async resolveCodeAction(action, token, next) {
            // ironls accepts the origin explicitly. Versions alone can match
            // several open documents; resolving against the wrong one can edit it.
            const document = actionDocuments.get(action);
            if (!document) return next(action, token);
            if (document.isClosed || token.isCancellationRequested) return action;
            const params = {
              ...session.code2ProtocolConverter.asCodeActionSync(action),
              textDocument: session.code2ProtocolConverter.asTextDocumentIdentifier(document),
            };
            try {
              const resolved = await session.sendRequest(CodeActionResolveRequest.type, params, token);
              return session.protocol2CodeConverter.asCodeAction(resolved, token);
            } catch (error) {
              return session.handleFailedRequest(CodeActionResolveRequest.type, token, error, action);
            }
          },
        },
        synchronize: { configurationSection: 'iron.inlayHints' },
        initializationOptions: { inlayHints: cfg.get('inlayHints') },
        diagnosticPullOptions: { onChange: true, onSave: true },
        outputChannel: output,
        traceOutputChannel: trace,
      });
    client = session;
    client.onDidChangeState(({ newState }) => update(State[newState]));
    await client.start();
    logEvent(output, 'info', 'lsp.initialize.ok', { path: serverPath, version: server.version });
  }
  function restart(): Promise<void> {
    pending = pending.then(start).catch(error => {
      update('Failed');
      logEvent(output, 'error', 'lsp.initialize.failed', { reason: String(error) });
      void vscode.window.showErrorMessage('Iron language server failed to start. See Iron Language Server output.');
    });
    return pending;
  }
  async function explain(summary: boolean): Promise<void> {
    const editor = vscode.window.activeTextEditor;
    if (editor?.document.languageId !== 'iron' || !client?.isRunning()) return;
    const uri = editor.document.uri.toString();
    const pos = editor.selection.active;
    const args: (string | number)[] = [uri];
    if (summary) {
      const word = editor.document.getWordRangeAtPosition(pos);
      const name = await vscode.window.showInputBox({ prompt: 'Function name', value: word && editor.document.getText(word) });
      if (!name) return;
      args.push(name);
    } else {
      args.push(pos.line, pos.character);
    }
    const command = summary ? 'iron.borrowWhySummary' : 'iron.borrowWhy';
    if (!client.initializeResult?.capabilities.executeCommandProvider?.commands.includes(command)) {
      void vscode.window.showInformationMessage('This ironls version does not provide borrow explanations.');
      return;
    }
    const result = await vscode.commands.executeCommand(command, ...args);
    if (result == null) {
      void vscode.window.showInformationMessage('No borrow explanation available here.');
      return;
    }
    const doc = await vscode.workspace.openTextDocument({ language: 'json', content: JSON.stringify(result, null, 2) });
    await vscode.window.showTextDocument(doc, vscode.ViewColumn.Beside);
  }
  context.subscriptions.push(
    vscode.commands.registerCommand('iron-lsp.restartServer', restart),
    vscode.commands.registerCommand('iron-lsp.showOutput', () => output.show(true)),
    vscode.commands.registerCommand('iron-lsp.explainBorrow', () => explain(false)),
    vscode.commands.registerCommand('iron-lsp.explainFunction', () => explain(true)),
    vscode.commands.registerCommand('iron-lsp.diagnose', () => runDiagnose({
      extensionVersion: version, ironlsPath: serverPath ?? '', ironlsVersion: server?.version ?? null,
      channel: channel(), cliPath: cli, cliVersion: tool?.version, commits: warned,
      compatibleRange: range, client, statusText: status.text,
    })),
    vscode.workspace.onDidChangeConfiguration(event => {
      if (event.affectsConfiguration('iron.debug.ironPath')) refresh();
      if (event.affectsConfiguration('iron.languageServer.path') ||
          event.affectsConfiguration('iron.languageServer.trace.server')) void restart();
    }),
  );
  await restart();
  registerUpdates(context, output, () => ({ build: server, bundled: serverPath === bundled }), refresh);
}

export async function deactivate(): Promise<void> {
  deactivating = true;
  await pending;
  await client?.dispose();
  client = undefined;
}
