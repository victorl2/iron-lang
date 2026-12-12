import * as vscode from 'vscode';
import * as fs from 'node:fs';
import * as path from 'node:path';
import type { LanguageClient } from 'vscode-languageclient/node';

export interface DiagnoseArgs {
  channel: string;
  cliPath?: string;
  cliVersion?: string;
  commits: string;
  extensionVersion: string;
  ironlsPath: string;
  ironlsVersion: string | null;
  compatibleRange: string;
  client: LanguageClient | undefined;
  statusText: string;
}

export async function runDiagnose(a: DiagnoseArgs): Promise<void> {
  const now = new Date().toISOString();
  const folder =
    vscode.workspace.workspaceFolders?.[0]?.uri.fsPath ?? 'NONE';
  const ironToml =
    folder !== 'NONE' ? pathIfExists(path.join(folder, 'iron.toml')) : 'NO';

  const caps = a.client?.initializeResult?.capabilities;
  const capsSummary = caps ? Object.keys(caps).sort().join(', ') : 'UNAVAILABLE';
  const status = a.client?.isRunning() ? 'running' : 'not-started';

  const payload = [
    'Iron LSP Diagnose Report',
    '========================',
    `Timestamp:           ${now}`,
    `Extension version:   ${a.extensionVersion}`,
    `Editor:              VSCode ${vscode.version}`,
    `Platform:            ${process.platform}-${process.arch}`,
    '',
    `Channel:             ${a.channel}`,
    `Toolchain path:      ${a.cliPath ?? 'NOT FOUND'}`,
    `Toolchain version:   ${a.cliVersion ?? 'UNAVAILABLE'}`,
    ...(a.commits ? ['WARNING: server and toolchain commits differ: ' + a.commits] : []),
    '',
    'ironls binary',
    '-------------',
    `Resolved path:       ${a.ironlsPath || 'NOT FOUND'}`,
    `Version reported:    ${a.ironlsVersion ?? 'UNAVAILABLE'}`,
    `Compatible range:    ${a.compatibleRange || '(none)'}`,
    '',
    'Workspace',
    '---------',
    `Root:                ${folder}`,
    `iron.toml found:     ${ironToml}`,
    '',
    'LSP session',
    '-----------',
    `Server capabilities: ${capsSummary}`,
    `Status bar:          ${a.statusText}`,
    `Status:              ${status}`,
    '',
    'Logs: View > Output > Iron Language Server',
    '',
  ].join('\n');

  const doc = await vscode.workspace.openTextDocument({
    content: payload,
    language: 'plaintext',
  });
  await vscode.window.showTextDocument(doc, { preview: false });
}

function pathIfExists(p: string): string {
  try {
    return fs.statSync(p).isFile() ? p : 'NO';
  } catch {
    return 'NO';
  }
}
