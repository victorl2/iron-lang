import { spawnSync } from 'node:child_process';
import { compare, parse } from 'semver';

export interface Build {
  version: string;
  base: string;
  dev: number;
  commit?: string;
}

export function parseBuild(version: unknown): Build {
  if (typeof version !== 'string' || !parse(version)) throw new Error('Invalid Iron version');
  const match = /^(.*)([.-])dev\.(\d+)\+g([0-9a-f]{7,64})$/.exec(version);
  if (!match) {
    if (/[.-]dev\.\d/.test(version)) throw new Error('Invalid development commit');
    return { version, base: version.split('+')[0], dev: 0 };
  }
  const dev = Number(match[3]);
  let base = match[1];
  if (match[2] === '-') {
    // After a stable tag CMake increments the patch for the -dev.N version.
    const v = parse(base);
    if (!v || !v.patch) throw new Error('Invalid development base');
    base = [v.major, v.minor, v.patch - 1].join('.');
  }
  if (!parse(base) || !Number.isSafeInteger(dev) || dev < 1) throw new Error('Invalid development version');
  return { version, base, dev, commit: match[4] };
}

export function sameCommit(a: string, b: string): boolean {
  return a.startsWith(b) || b.startsWith(a);
}

export function buildOrder(candidate: Build, running: Build): number {
  return compare(candidate.base, running.base) || candidate.dev - running.dev ||
    (candidate.commit && running.commit && !sameCommit(candidate.commit, running.commit) ? 1 : 0);
}

export function probe(file: string, name: string): Build | undefined {
  const run = (args: string[]) => spawnSync(file, args, {
    encoding: 'utf8', timeout: 3000, windowsHide: true, maxBuffer: 65536,
  });
  const json = run(['--version', '--json']);
  if (json.status === 0) {
    try {
      const info = JSON.parse(json.stdout);
      const build = parseBuild(info.version);
      if (info.base === build.base && info.dev === build.dev &&
          typeof info.commit === 'string' && /^[a-f0-9]{7,64}$/.test(info.commit) &&
          (!build.commit || sameCommit(build.commit, info.commit))) {
        return { ...build, commit: info.commit };
      }
      if (info.commit === 'unknown' && !build.commit && info.base === build.base && info.dev === build.dev) return build;
    } catch { /* Older binaries print help or text for the extra argument. */ }
  }
  const plain = run(['--version']);
  if (plain.status !== 0) return undefined;
  const [program, version] = plain.stdout.trim().split(/\s+/);
  if (program !== name) return undefined;
  try { return parseBuild(version); } catch { return undefined; }
}
