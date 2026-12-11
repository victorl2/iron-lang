import * as vscode from 'vscode';
import { spawnSync } from 'node:child_process';
import * as fs from 'node:fs';
import * as path from 'node:path';

const settings = { ironls: 'iron.languageServer.path', iron: 'iron.debug.ironPath' };

function executable(file: string): boolean {
  try {
    fs.accessSync(file, fs.constants.X_OK);
    return fs.statSync(file).isFile();
  } catch {
    return false;
  }
}

export function settingError(message: string, setting: string): void {
  void vscode.window.showErrorMessage(message, 'Open Settings').then(choice => {
    if (choice) return vscode.commands.executeCommand('workbench.action.openSettings', '@id:' + setting);
  });
}

export function findTool(name: keyof typeof settings, bundled?: string): string | undefined {
  const setting = settings[name];
  const configured = vscode.workspace.getConfiguration().get<string>(setting)?.trim();
  const filename = process.platform === 'win32' ? name + '.exe' : name;
  const candidates = configured ? [configured] : [
    ...(bundled ? [bundled] : []),
    ...(process.env.PATH ?? '').split(path.delimiter).filter(dir => path.isAbsolute(dir))
      .map(dir => path.join(dir, filename)),
  ];
  const found = candidates.find(file => path.isAbsolute(file) && executable(file));
  if (!found) settingError(`Iron could not find an executable ${name}${configured ? ' at ' + configured : ''}. Set ${setting} to its absolute path.`, setting);
  return found;
}

// The extension supports the numeric release line, including its alpha builds.
export function checkedVersion(file: string, name: keyof typeof settings, range: string): string | undefined {
  const result = spawnSync(file, ['--version'], { encoding: 'utf8', timeout: 3000 });
  const match = result.status === 0 && result.stdout.startsWith(name + ' ') && result.stdout.trim().match(
    /^(?:ironls|iron)\s+(\d+\.\d+\.\d+(?:-[\w.-]+)?)/);
  const version = match ? match[1] : undefined;
  const bounds = range.match(/^>=\s*([\d.]+),\s*<\s*([\d.]+)$/);
  function compare(a: string, b: string): number {
    const left = a.split(/[.-]/).slice(0, 3).map(Number);
    const right = b.split('.').map(Number);
    return left[0] - right[0] || left[1] - right[1] || left[2] - right[2];
  }
  if (version && bounds && compare(version, bounds[1]) >= 0 && compare(version, bounds[2]) < 0) return version;
  settingError(`Iron found ${name} at ${file} (version ${version ?? 'unknown'}). This extension requires ${range}. Select a compatible executable in ${settings[name]}.`, settings[name]);
  return undefined;
}

export function ironCli(): string | undefined {
  const file = findTool('iron');
  const range = vscode.extensions.getExtension('iron-lang.iron-lsp')!.packageJSON.ironLspCompatibleIronlsRange;
  return file && checkedVersion(file, 'iron', range) ? file : undefined;
}
