import * as vscode from 'vscode';
import { ironCli, managedEnvironment } from './server';

const commands = ['build', 'check', 'test'] as const;
type Command = typeof commands[number];

function task(folder: vscode.WorkspaceFolder, definition: vscode.TaskDefinition, file: string): vscode.Task {
  const command: Command = definition.command;
  const target = definition.file ?? (command === 'check' ? '${file}' : undefined);
  const execution = new vscode.ProcessExecution(file, target ? [command, target] : [command], {
    cwd: folder.uri.fsPath, env: { ...managedEnvironment(file), NO_COLOR: '1' },
  });
  const result = new vscode.Task(definition, folder, command, 'iron', execution, '$iron');
  if (command === 'build') result.group = vscode.TaskGroup.Build;
  if (command === 'test') result.group = vscode.TaskGroup.Test;
  return result;
}

export function registerTasks(context: vscode.ExtensionContext): void {
  context.subscriptions.push(vscode.tasks.registerTaskProvider('iron', {
    provideTasks() {
      const folders = vscode.workspace.workspaceFolders ?? [];
      if (!folders.length) return [];
      const file = ironCli();
      return file ? folders.flatMap(folder => commands.map(command => task(folder, { type: 'iron', command }, file))) : [];
    },
    resolveTask(configured) {
      if (!commands.includes(configured.definition.command)) return undefined;
      const folder = configured.scope;
      if (!folder || typeof folder === 'number') return undefined;
      const file = ironCli();
      return file ? task(folder, configured.definition, file) : undefined;
    },
  }));
}
