import * as http from 'node:http';
import * as https from 'node:https';
import { createHash } from 'node:crypto';
import { createWriteStream } from 'node:fs';
import { pipeline } from 'node:stream/promises';
import { Transform } from 'node:stream';
import { Build, parseBuild } from './version';

export const manifestURL = 'https://github.com/victorl2/iron-lang/releases/download/dev/manifest.json';
const assetHosts = new Set(['release-assets.githubusercontent.com', 'objects.githubusercontent.com',
  'github-releases.githubusercontent.com']);

export interface Asset { name: string; size: number; sha256: string }
export interface Manifest extends Build { commit: string; assets: Map<string, Asset> }
export class IntegrityError extends Error {}

export function endpoint(setting: string): URL {
  const url = new URL(setting || manifestURL);
  if (url.href === manifestURL) return url;
  if (!['127.0.0.1', '[::1]'].includes(url.hostname) || !['http:', 'https:'].includes(url.protocol) ||
      url.username || url.password || url.search || url.hash) throw new Error('Test manifest must use a loopback address');
  return url;
}

export function allowedRedirect(next: URL, source: URL): boolean {
  if (next.username || next.password) return false;
  if (source.href !== manifestURL) return next.origin === source.origin;
  return next.protocol === 'https:' && !next.port && assetHosts.has(next.hostname);
}

async function response(url: URL, source: URL, signal: AbortSignal): Promise<http.IncomingMessage> {
  for (let i = 0; i <= 5; ++i) {
    const res = await new Promise<http.IncomingMessage>((resolve, reject) => {
      (url.protocol === 'https:' ? https : http).get(url, { signal, headers: { 'User-Agent': 'iron-lsp' } }, resolve)
        .once('error', reject);
    });
    if (res.statusCode === 200) return res;
    res.destroy();
    if (![301, 302, 303, 307, 308].includes(res.statusCode ?? 0) || !res.headers.location) {
      throw new Error(url.pathname.split('/').pop() + ' returned HTTP ' + res.statusCode);
    }
    url = new URL(res.headers.location, url);
    if (!allowedRedirect(url, source)) throw new Error('Refused download redirect to ' + url.origin);
  }
  throw new Error('Too many download redirects');
}

export function parseManifest(json: string): Manifest {
  const data = JSON.parse(json);
  const build = parseBuild(data.version);
  if (typeof data.commit !== 'string' || !/^[0-9a-f]{40}$/.test(data.commit) ||
      (build.commit && !data.commit.startsWith(build.commit)) || typeof data.date !== 'string' ||
      !/^\d{4}-\d{2}-\d{2}$/.test(data.date) ||
      !Array.isArray(data.assets)) throw new Error('Invalid development manifest');
  const assets = new Map<string, Asset>();
  for (const a of data.assets) {
    if (!a || typeof a.name !== 'string' || !/^[a-zA-Z0-9][a-zA-Z0-9.+_-]*$/.test(a.name) ||
        !Number.isSafeInteger(a.size) || a.size < 0 || typeof a.sha256 !== 'string' ||
        !/^[a-f0-9]{64}$/.test(a.sha256) || assets.has(a.name)) throw new Error('Invalid development asset');
    assets.set(a.name, a);
  }
  return { ...build, commit: data.commit, assets };
}

export async function readManifest(url: URL): Promise<Manifest> {
  const res = await response(url, url, AbortSignal.timeout(30_000));
  const chunks: Buffer[] = [];
  let size = 0;
  for await (const chunk of res) {
    size += chunk.length;
    if (size > 1024 * 1024) throw new Error('Manifest exceeds 1 MiB');
    chunks.push(chunk);
  }
  return parseManifest(Buffer.concat(chunks).toString('utf8'));
}

export function platformName(platform = process.platform, arch = process.arch): string {
  const os = platform === 'darwin' ? 'macos' : platform === 'win32' ? 'windows' : platform;
  return os + '-' + (arch === 'x64' ? 'x86_64' : arch);
}

export function asset(manifest: Manifest, name: string): Asset {
  const entry = manifest.assets.get(name);
  if (!entry) throw new Error('No development asset for this host: ' + name);
  return entry;
}

export async function download(url: URL, entry: Asset, destination: string): Promise<void> {
  const hash = createHash('sha256');
  let size = 0;
  const res = await response(new URL(entry.name, url), url, AbortSignal.timeout(300_000));
  const mismatch = () => new IntegrityError('Size or SHA-256 mismatch for ' + entry.name);
  await pipeline(res, new Transform({
    transform(chunk, _, callback) {
      size += chunk.length;
      if (size > entry.size) return callback(mismatch());
      hash.update(chunk);
      callback(null, chunk);
    },
  }), createWriteStream(destination, { flags: 'wx', mode: 0o600 }));
  if (size !== entry.size || hash.digest('hex') !== entry.sha256) throw mismatch();
}
