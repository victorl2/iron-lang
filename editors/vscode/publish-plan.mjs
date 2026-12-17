// Decides what .github/workflows/publish-extension.yml uploads to the
// Marketplace for a tagged release, before anything asks for a credential.
//
//   node publish-plan.mjs <tag> <directory> [listing.json]
//
// <directory> holds the release's four iron-lsp-<target>-X.Y.Z.vsix files and
// their .sha256 files. X.Y.Z is the release's latest Marketplace version: the
// numbers of the tag, or its latest repackaging (marketplace.mjs). The files
// of the release's earlier versions may be there too and are ignored. The listing is the Marketplace's public answer for the
// extension (asked here, without credentials, unless a file is given).
//
// A version number can be uploaded once, so this is strict:
// - every package must match its checksum and be the package of this tag:
//   publisher, name, the tag's latest Marketplace version, its target, and
//   the pre-release flag the tag implies;
// - the version must be higher than every version listed. When it is the
//   highest one listed, only the targets that are not listed yet are
//   uploaded, which is how a rerun finishes a partial upload;
// - a lower version, an extension that is not listed (which is also how a
//   wrong identifier looks) or a listing that cannot be read is refused.
//
// Prints the plan, and writes `packages` (the files to upload, one per line)
// to $GITHUB_OUTPUT when it is set. docs/dev/vscode-marketplace.md.
import { createHash } from 'node:crypto';
import { execFileSync } from 'node:child_process';
import { appendFileSync, existsSync, readFileSync, readdirSync } from 'node:fs';
import { basename, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { extensionId, packageVersion, platforms, publisher } from './marketplace.mjs';

const numbers = (version) => {
  const match = /^(\d+)\.(\d+)\.(\d+)$/.exec(version);
  if (!match) throw new Error('Not a Marketplace version: ' + version);
  return match.slice(1).map(Number);
};
export function compare(a, b) {
  const [x, y] = [numbers(a), numbers(b)];
  for (let i = 0; i < 3; i++) if (x[i] !== y[i]) return x[i] < y[i] ? -1 : 1;
  return 0;
}

// listing: the `versions` of the Marketplace's answer, [{ version, targetPlatform }].
// Returns the targets to upload and the targets already there.
export function plan(version, targets, listing) {
  if (!Array.isArray(listing)) throw new Error(`${extensionId} is not listed on the Marketplace: refusing (a wrong identifier, or the listing cannot be seen)`);
  if (listing.length === 0) throw new Error(`${extensionId} is listed without any version: refusing to guess`);
  const highest = listing.map(entry => entry.version).reduce((a, b) => (compare(a, b) >= 0 ? a : b));
  const order = compare(version, highest);
  if (order < 0) throw new Error(`${version} is not higher than ${highest}, the highest version on the Marketplace`);
  const listed = new Set(listing.filter(entry => entry.version === version).map(entry => entry.targetPlatform ?? 'universal'));
  if (listed.has('universal')) throw new Error(`${version} is listed as a universal package: platform packages cannot be added to it`);
  return { highest, upload: targets.filter(target => !listed.has(target)), skip: targets.filter(target => listed.has(target)) };
}

// What a package says about itself, from its extension.vsixmanifest.
export function identity(manifest) {
  const tag = /<Identity\b[^>]*>/.exec(manifest)?.[0] ?? '';
  const attribute = (name) => new RegExp(`\\s${name}="([^"]*)"`).exec(tag)?.[1];
  return {
    publisher: attribute('Publisher'), name: attribute('Id'), version: attribute('Version'), target: attribute('TargetPlatform'),
    preRelease: /<Property\s+Id="Microsoft\.VisualStudio\.Code\.PreRelease"\s+Value="true"/.test(manifest),
  };
}

// The four packages of <tag> in <directory>, checked. Returns { version, files: { target: path } }.
export function packages(tag, directory, read = (file) => execFileSync('unzip', ['-p', file, 'extension.vsixmanifest'], { encoding: 'utf8' })) {
  if (!/^v\d/.test(tag)) throw new Error('Not a release tag: ' + tag);
  const { version, preRelease, marketplace, repackaging } = packageVersion(tag.slice(1));
  if (!marketplace) throw new Error(tag + ' is a development build: never uploaded');
  // The release keeps the packages of its earlier Marketplace versions beside
  // the latest repackaging: they are already uploaded and are left alone.
  const earlier = [];
  for (let which = 0; which < repackaging; which++)
    for (const target of Object.keys(platforms)) earlier.push(`iron-lsp-${target}-${packageVersion(tag.slice(1), which).version}.vsix`);
  const found = readdirSync(directory).filter(name => name.endsWith('.vsix') && !earlier.includes(name)).sort();
  const expected = Object.keys(platforms).map(target => `iron-lsp-${target}-${version}.vsix`).sort();
  if (found.join() !== expected.join()) throw new Error(`Expected exactly ${expected.join(', ')}; found ${found.join(', ') || 'nothing'}`);
  const files = {};
  for (const target of Object.keys(platforms)) {
    const file = join(directory, `iron-lsp-${target}-${version}.vsix`);
    if (!existsSync(file + '.sha256')) throw new Error(basename(file) + ' has no .sha256');
    const want = readFileSync(file + '.sha256', 'utf8').trim().split(/\s+/)[0];
    const have = createHash('sha256').update(readFileSync(file)).digest('hex');
    if (want !== have) throw new Error(`${basename(file)} has SHA-256 ${have}, its .sha256 says ${want}`);
    const is = identity(read(file));
    const must = { publisher, name: 'iron-lsp', version, target, preRelease };
    for (const key of Object.keys(must))
      if (is[key] !== must[key]) throw new Error(`${basename(file)}: ${key} is ${is[key]}, the package of ${tag} for ${target} has ${must[key]}`);
    files[target] = file;
  }
  return { version, preRelease, files };
}

// The Marketplace's public listing: undefined when the extension is not there.
export async function listing(id = extensionId) {
  const response = await fetch('https://marketplace.visualstudio.com/_apis/public/gallery/extensionquery', {
    method: 'POST',
    headers: { Accept: 'application/json;api-version=7.2-preview.1', 'Content-Type': 'application/json' },
    body: JSON.stringify({ filters: [{ criteria: [{ filterType: 7, value: id }] }], flags: 1 }),   // 7: by identifier; 1: with versions
  });
  if (!response.ok) throw new Error('The Marketplace answered ' + response.status + ' for ' + id);
  return answer(await response.json(), id);
}
export function answer(json, id = extensionId) {
  const extensions = json?.results?.[0]?.extensions;
  if (!Array.isArray(extensions)) throw new Error('The Marketplace listing cannot be read');
  const extension = extensions.find(entry => `${entry.publisher?.publisherName}.${entry.extensionName}`.toLowerCase() === id.toLowerCase());
  if (!extension) return undefined;
  if (!Array.isArray(extension.versions) || extension.versionsTruncated) throw new Error('The Marketplace listing has no complete list of versions');
  return extension.versions;
}

if (process.argv[1] === fileURLToPath(import.meta.url)) {
  const [tag, directory, saved] = process.argv.slice(2);
  if (!tag || !directory) {
    console.error('usage: node publish-plan.mjs <tag> <directory> [listing.json]');
    process.exit(2);
  }
  try {
    const { version, preRelease, files } = packages(tag, directory);
    const listed = saved ? answer(JSON.parse(readFileSync(saved, 'utf8'))) : await listing();
    const { highest, upload, skip } = plan(version, Object.keys(files), listed);
    console.log(`${extensionId} ${version}${preRelease ? ' (pre-release)' : ''} from ${tag}; highest version on the Marketplace: ${highest}`);
    for (const target of skip) console.log(`  skip    ${basename(files[target])}: ${version} for ${target} is already on the Marketplace`);
    for (const target of upload) console.log(`  upload  ${basename(files[target])}`);
    if (upload.length === 0) console.log('Nothing to upload.');
    if (process.env.GITHUB_OUTPUT)
      appendFileSync(process.env.GITHUB_OUTPUT, `packages<<EOF\n${upload.map(target => basename(files[target])).join('\n')}\nEOF\n`);
  } catch (error) {
    console.error('Refusing to publish: ' + error.message);
    process.exit(1);
  }
}
