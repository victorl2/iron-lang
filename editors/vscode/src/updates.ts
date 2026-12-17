import * as fs from 'node:fs/promises';
import * as path from 'node:path';
import * as vscode from 'vscode';
import { asset, download, endpoint, IntegrityError, platformName, readManifest } from './release';
import { installedBuild, installVerified } from './installation';
import { prepareToolchain } from './toolchain';
import { Build, buildOrder } from './version';
import { sameExtension, vsixIdentity } from './vsix';

export function channel(): string {
  return vscode.workspace.getConfiguration('iron').get<string>('channel', 'release');
}

interface Running { build?: Build; bundled: boolean }

export function registerUpdates(context: vscode.ExtensionContext, output: vscode.OutputChannel,
                                running: () => Running, refresh: () => void): void {
  const settings = () => vscode.workspace.getConfiguration('iron');
  const storage = context.globalStorageUri.fsPath;
  let pending: Build | undefined;
  let checking: Promise<string> | undefined;
  let disposed = false;
  let lastAutomatic = -Infinity;

  async function check(allowDowngrade: boolean): Promise<string> {
    if (channel() !== 'dev') return 'Development updates are off on the release channel.';
    const { build, bundled } = running();
    if (!build) return 'Update deferred until the running ironls version is available.';
    const override = () => Boolean(settings().get<string>('languageServer.path')?.trim());
    const managing = () => settings().get('manageToolchain') && !settings().get<string>('debug.ironPath')?.trim();
    const replace = () => bundled && !override();
    if (!replace() && !managing()) return 'Using an external ironls. Server replacement is disabled.';
    const url = endpoint(settings().get<string>('developmentManifestUrl', ''));
    const current = () => !disposed && channel() === 'dev' && running().build === build &&
      endpoint(settings().get<string>('developmentManifestUrl', '')).href === url.href;
    const observed = await installedBuild(storage);
    const manifest = await readManifest(url);
    const order = buildOrder(manifest, pending ?? build);
    const older = order < 0 || Boolean(observed && buildOrder(manifest, observed) < 0);
    if (allowDowngrade && !older) return 'The development manifest does not contain an older build.';
    let install = false;
    if (replace() && (order !== 0 || older)) {
      if (older && !allowDowngrade) return 'Development manifest is older. Keeping the installed build.';
      asset(manifest, 'iron-lsp-' + platformName() + '.vsix');
      if (!current()) return 'Update cancelled after a configuration change.';
      const action = older ? 'Downgrade' : 'Install Update';
      install = (!older && settings().get<boolean>('autoUpdate', false)) ||
        await vscode.window.showInformationMessage('Iron ' + manifest.version + ' is available (installed ' +
          (observed ?? pending ?? build).version + ').', action) === action;
      if (!install) return 'Kept the installed build.';
    }
    const tools = managing() && (install || buildOrder(manifest, build) === 0 || pending?.commit === manifest.commit);
    if (!install && !tools) {
      if (!replace()) return 'External ironls selected. No matching managed toolchain requested or available.';
      return pending ? 'Development update installed. Reload the window to use it.' : 'Iron is up to date.';
    }
    if (!current()) return 'Update cancelled after a configuration change.';
    await fs.mkdir(storage, { recursive: true });
    const stage = await fs.mkdtemp(path.join(storage, 'download-'));
    try {
      const vsix = path.join(stage, 'iron-lsp.vsix');
      if (install) {
        const name = 'iron-lsp-' + platformName() + '.vsix';
        await download(url, asset(manifest, name), vsix);
        // VS Code installs a file of another publisher or name beside this
        // extension instead of replacing it (#2004).
        const identity = await vsixIdentity(vsix, name).catch(error => {
          throw new IntegrityError((error instanceof Error ? error.message : String(error)) + '. Not installed.');
        });
        const id = identity.publisher + '.' + identity.name;
        if (!sameExtension(id, context.extension.id)) {
          throw new IntegrityError(`${name} is the extension ${id}, not ${context.extension.id}. Not installed.`);
        }
      }
      if (tools && managing()) await prepareToolchain(storage, stage, url, manifest);
      if (!current()) return 'Update cancelled after a configuration change.';
      if (install) {
        await installVerified(storage, stage, observed, manifest, () => {
          if (!current() || !replace()) throw new Error('Server replacement cancelled after a configuration change.');
          return vscode.commands.executeCommand('workbench.extensions.installExtension', vscode.Uri.file(vsix), { donotSync: true });
        });
        pending = manifest;
        void vscode.window.showInformationMessage('Installed Iron ' + manifest.version + '. Reload to use it.', 'Reload Window')
          .then(choice => { if (choice) return vscode.commands.executeCommand('workbench.action.reloadWindow'); });
      }
      refresh();
      return (install ? 'Installed development VSIX ' : 'Matching development toolchain ready: ') + manifest.version;
    } finally {
      await fs.rm(stage, { recursive: true, force: true });
    }
  }

  function run(manual: boolean, allowDowngrade = false): Promise<string> | undefined {
    if (checking) return checking;
    if (!manual && (channel() !== 'dev' || Date.now() - lastAutomatic < 3600_000)) return;
    if (!manual) lastAutomatic = Date.now();
    checking = check(allowDowngrade).catch(error => {
      if (error instanceof IntegrityError) void vscode.window.showWarningMessage('Iron: ' + error.message);
      return 'Development update failed: ' + (error instanceof Error ? error.message : String(error));
    }).then(message => { output.appendLine('Iron: ' + message); return message; })
      .finally(() => { checking = undefined; });
    return checking;
  }
  const timer = setInterval(() => { void run(false); }, 3600_000);
  context.subscriptions.push({ dispose() { disposed = true; clearInterval(timer); } },
    vscode.commands.registerCommand('iron.checkForUpdates', () => run(true)),
    vscode.commands.registerCommand('iron.installOlderDevelopmentBuild', () => run(true, true)),
    vscode.workspace.onDidChangeConfiguration(event => {
      if (event.affectsConfiguration('iron.channel') || event.affectsConfiguration('iron.manageToolchain')) {
        refresh();
        void run(false);
      }
    }));
  void run(false);
}
