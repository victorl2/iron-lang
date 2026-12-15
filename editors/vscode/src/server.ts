import * as vscode from 'vscode';
import { Build, probe } from './version';
import { satisfies } from 'semver';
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

let managedCli: string | undefined;
let managedHome: string | undefined;
export function selectManagedCli(file: string | undefined, storage: string): void {
  managedCli = file;
  managedHome = path.join(storage, 'home');
}

// Scope first-use LLVM downloads and compiler caches to extension storage.
export function managedEnvironment(cli: string): Record<string, string> | undefined {
  if (cli !== managedCli || !managedHome || vscode.workspace.getConfiguration('iron').get<string>('debug.ironPath')?.trim())
    return undefined;
  fs.mkdirSync(managedHome, { recursive: true });
  return { HOME: managedHome, USERPROFILE: managedHome };
}

export function findTool(name: keyof typeof settings, bundled?: string, quiet = false): string | undefined {
  const setting = settings[name];
  const configured = vscode.workspace.getConfiguration().get<string>(setting)?.trim();
  const filename = process.platform === 'win32' ? name + '.exe' : name;
  const candidates = configured ? [configured] : [
    ...(name === 'iron' && managedCli ? [managedCli] : []),
    ...(bundled ? [bundled] : []),
    ...(process.env.PATH ?? '').split(path.delimiter).filter(dir => path.isAbsolute(dir))
      .map(dir => path.join(dir, filename)),
  ];
  const found = candidates.find(file => path.isAbsolute(file) && executable(file));
  if (!found && !quiet) settingError(`Iron could not find an executable ${name}${configured ? ' at ' + configured : ''}. Set ${setting} to its absolute path.`, setting);
  return found;
}

// The extension supports the numeric release line, including its alpha builds.
export function checkedVersion(file: string, name: keyof typeof settings, range: string): Build | undefined {
  const build = probe(file, name);
  if (build && satisfies(build.base.split('-')[0], range.replace(',', ' '))) return build;
  settingError(`Iron found ${name} at ${file} (version ${build?.version ?? 'unknown'}). This extension requires ${range}. Select a compatible executable in ${settings[name]}.`, settings[name]);
  return undefined;
}

export function ironCli(): string | undefined {
  const file = findTool('iron');
  const range = vscode.extensions.getExtension('IronLanguage.iron-lsp')!.packageJSON.ironLspCompatibleIronlsRange;
  return file && checkedVersion(file, 'iron', range) ? file : undefined;
}
