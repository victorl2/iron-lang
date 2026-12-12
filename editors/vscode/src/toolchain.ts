import * as fs from 'node:fs/promises';
import { existsSync, readdirSync } from 'node:fs';
import * as path from 'node:path';
import { execFile } from 'node:child_process';
import { promisify } from 'node:util';
import { asset, download, Manifest, platformName } from './release';
import { Build, probe, sameCommit } from './version';

const run = promisify(execFile);
const exe = process.platform === 'win32' ? '.exe' : '';

export function toolchainRoot(storage: string, build: Build): string {
  return path.join(storage, 'toolchains', platformName(), build.version, build.commit ?? 'unknown');
}

export function toolchainCli(root: string): string { return path.join(root, 'bin', 'iron' + exe); }

export function matchingCli(storage: string, build: Build): string | undefined {
  const root = toolchainRoot(storage, build);
  const cli = toolchainCli(root);
  if (existsSync(cli)) return cli;
  // Older text probes can identify a development commit only by its short hash.
  if (build.commit?.length === 40 || !existsSync(path.dirname(root))) return undefined;
  const matches = readdirSync(path.dirname(root)).filter(id => /^[a-f0-9]{40}$/.test(id) &&
    (!build.commit || id.startsWith(build.commit)));
  if (matches.length !== 1) return undefined;
  return toolchainCli(path.join(path.dirname(root), matches[0]));
}

export async function prepareToolchain(storage: string, stage: string, url: URL, manifest: Manifest): Promise<void> {
  const destination = toolchainRoot(storage, manifest);
  try { await fs.access(toolchainCli(destination)); return; }
  catch (error) { if ((error as NodeJS.ErrnoException).code !== 'ENOENT') throw error; }

  const host = platformName();
  const suffix = manifest.version.replace('+', '.') + '-' + host;
  const cli = asset(manifest, 'iron-' + suffix + (process.platform === 'win32' ? '.zip' : '.tar.gz'));
  const rt = asset(manifest, 'iron-rt-' + suffix + '.tar.gz');
  for (const entry of [cli, rt]) await download(url, entry, path.join(stage, entry.name));

  // Modern Windows includes bsdtar, which reads both ZIP and gzip archives.
  const tar = process.platform === 'win32'
    ? path.join(process.env.SystemRoot!, 'System32', 'tar.exe') : '/usr/bin/tar';
  const root = path.join(stage, 'prefix');
  await fs.mkdir(root);
  await run(tar, ['-xf', path.join(stage, cli.name), '-C', root]);
  const runtime = path.join(root, 'lib', 'iron', 'rt', host);
  await fs.mkdir(runtime, { recursive: true });
  await run(tar, ['-xf', path.join(stage, rt.name), '--strip-components=1', '-C', runtime]);
  const fields = new Map((await fs.readFile(path.join(runtime, 'rt.txt'), 'utf8')).trim().split(/\r?\n/)
    .map(line => line.split(/\s+/, 2) as [string, string]));
  const commit = fields.get('commit') ?? '';
  if (fields.get('target') !== host || fields.get('version') !== manifest.version ||
      !/^[a-f0-9]{7,64}$/.test(commit) || !sameCommit(commit, manifest.commit)) {
    throw new Error('Runtime version, commit or target differs from the development manifest');
  }
  for (const name of ['iron', 'ironc']) {
    const build = probe(path.join(root, 'bin', name + exe), name);
    if (build?.version !== manifest.version || !build.commit || !sameCommit(build.commit, manifest.commit))
      throw new Error(name + ' version differs from the development manifest');
  }
  await fs.mkdir(path.dirname(destination), { recursive: true });
  try { await fs.rename(root, destination); }
  catch (error) {
    // Another window may have finished the same verified installation.
    if (!['EEXIST', 'ENOTEMPTY', 'EPERM'].includes((error as NodeJS.ErrnoException).code ?? '')) throw error;
    await fs.access(toolchainCli(destination));
  }
}
