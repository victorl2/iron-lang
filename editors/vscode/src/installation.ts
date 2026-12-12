import * as fs from 'node:fs/promises';
import * as path from 'node:path';
import { lock } from 'proper-lockfile';
import { Build, parseBuild } from './version';

const receipt = 'installed-development-build.json';

export async function installedBuild(storage: string): Promise<Build | undefined> {
  try {
    const data = JSON.parse(await fs.readFile(path.join(storage, receipt), 'utf8'));
    return { ...parseBuild(data.version), commit: data.commit };
  } catch (error) {
    if ((error as NodeJS.ErrnoException).code === 'ENOENT') return undefined;
    throw error;
  }
}

// Editor windows can run different bundled servers while a reload is pending. Serialize
// installation and discard a decision made against an obsolete installed build.
export async function installVerified(storage: string, stage: string, observed: Build | undefined,
                                      candidate: Build, install: () => PromiseLike<unknown>): Promise<void> {
  const release = await lock(storage, { lockfilePath: path.join(storage, '.vsix-install-lock'),
    retries: { retries: 3, minTimeout: 100, maxTimeout: 500 } });
  try {
    const latest = await installedBuild(storage);
    if (latest?.version !== observed?.version || latest?.commit !== observed?.commit)
      throw new Error('Another window updated Iron. Check for updates again.');
    const file = path.join(stage, receipt);
    await fs.writeFile(file, JSON.stringify({ version: candidate.version, commit: candidate.commit }));
    await install();
    await fs.rename(file, path.join(storage, receipt));
  } finally {
    await release();
  }
}
