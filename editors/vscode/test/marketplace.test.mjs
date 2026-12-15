// The version rule of docs/versioning.md ("The VS Code Marketplace version").
// Runs before every `npm run package`.
import assert from 'node:assert/strict';
import { readdirSync, readFileSync } from 'node:fs';
import { test } from 'node:test';
import { extensionId, packageVersion, publisher, repackagings } from '../marketplace.mjs';

const is = (version, preRelease, repackaging = 0) => ({ version, preRelease, marketplace: true, repackaging });

test('a tagged release carries the numbers of its tag, and its tag as the pre-release flag', () => {
  assert.deepEqual(packageVersion('8.0.0-alpha', 0), is('8.0.0', true));
  assert.deepEqual(packageVersion('8.1.0'), is('8.1.0', false));
  assert.deepEqual(packageVersion('10.12.3-beta'), is('10.12.3', true));
  assert.deepEqual(packageVersion('1.2.0-alpha.7'), is('1.2.0', true));
});

test('a repackaging of a release takes the next patch number, and is the package of the release from then on', () => {
  assert.equal(repackagings['8.0.0-alpha'], 1);
  assert.deepEqual(packageVersion('8.0.0-alpha'), is('8.0.1', true, 1));
  assert.deepEqual(packageVersion('8.0.0-alpha', 1), is('8.0.1', true, 1));
  // Only what is recorded can be built, so two builds never disagree about a number.
  assert.throws(() => packageVersion('8.0.0-alpha', 2), /no repackaging 2: record it/);
  assert.throws(() => packageVersion('8.1.0-alpha', 1), /has 0 repackagings/);
  for (const which of [-1, 0.5, '1', NaN]) assert.throws(() => packageVersion('8.0.0-alpha', which), /no repackaging/);
});

test('a release cannot take the numbers of another release or of its repackagings', () => {
  assert.throws(() => packageVersion('8.0.1-alpha'), /8\.0\.1 is on the Marketplace as a package of Iron 8\.0\.0-alpha: the release after it takes 8\.0\.2 or higher/);
  assert.throws(() => packageVersion('8.0.1'), /takes 8\.0\.2 or higher/);
  assert.throws(() => packageVersion('8.0.0'), /package of Iron 8\.0\.0-alpha/);
  assert.deepEqual(packageVersion('8.0.2-alpha'), is('8.0.2', true));
  assert.deepEqual(packageVersion('8.1.0-alpha'), is('8.1.0', true));
  assert.deepEqual(packageVersion('7.0.1-alpha'), is('7.0.1', true));
});

test('the record of repackagings names releases, with counts, and no number twice', () => {
  const taken = new Map();
  for (const [iron, count] of Object.entries(repackagings)) {
    assert.match(iron, /^\d+\.\d+\.\d+(-[0-9A-Za-z.-]+)?$/, iron);
    assert.ok(Number.isInteger(count) && count >= 1, iron);
    for (let which = 0; which <= count; which++) {
      const { version } = packageVersion(iron, which);
      assert.equal(taken.get(version), undefined, version);
      taken.set(version, iron);
    }
  }
});

test('a development build keeps its number and commit and is never a Marketplace package', () => {
  assert.deepEqual(packageVersion('8.0.0-alpha.dev.12+g12345678'),
    { version: '8.0.0-alpha.dev.12.g12345678', preRelease: false, marketplace: false, repackaging: 0 });
  assert.deepEqual(packageVersion('8.0.1-dev.3+g12345678'),
    { version: '8.0.1-dev.3.g12345678', preRelease: false, marketplace: false, repackaging: 0 });
  assert.throws(() => packageVersion('8.0.0-alpha.dev.12+g12345678', 1), /no repackaging/);
});

test('anything else is refused instead of guessed', () => {
  for (const version of ['', '8.0', 'v8.0.0', '8.0.0.1', '8.0.0+g1234567', '8.0.0-alpha.dev.3', '8.0.0-alpha.dev.x+g1234567'])
    assert.throws(() => packageVersion(version), version);
});

test('the manifest in the repository carries the latest Marketplace version of the release in VERSION', () => {
  const iron = readFileSync(new URL('../../../VERSION', import.meta.url), 'utf8').trim();
  for (const file of ['../package.json', '../package-lock.json']) {
    const { version } = JSON.parse(readFileSync(new URL(file, import.meta.url), 'utf8'));
    assert.equal(version, packageVersion(iron).version, file);
  }
});

test('the manifest, the source, the tests and the documentation name the Marketplace publisher', () => {
  const read = (file) => readFileSync(new URL(file, import.meta.url), 'utf8');
  const manifest = JSON.parse(read('../package.json'));
  assert.equal(manifest.publisher, publisher);
  assert.equal(manifest.publisher + '.' + manifest.name, extensionId);
  const files = ['../README.md', '../../../INSTALL.md', '../../../docs/dev/vscode-marketplace.md',
    '../../../scripts/vscode-release-packages.sh'];
  for (const dir of ['../src/', './', './e2e/', './channel/'])
    for (const name of readdirSync(new URL(dir, import.meta.url))) if (name.endsWith('.ts')) files.push(dir + name);
  // Any spelling of <publisher>.iron-lsp: the exact one, or lower case where
  // the text is a directory name VS Code wrote.
  for (const file of files)
    for (const [found] of read(file).matchAll(/[A-Za-z][A-Za-z0-9-]*\.iron-lsp\b/g))
      assert.ok(found === extensionId || found === extensionId.toLowerCase(), `${file} names ${found}`);
  for (const file of ['../README.md', '../../../INSTALL.md'])
    assert.ok(read(file).includes('code --install-extension ' + extensionId + ' --pre-release'), file);
});

test('the listing is Iron Language, and inside the editor the extension is Iron', () => {
  const read = (file) => readFileSync(new URL(file, import.meta.url), 'utf8');
  const manifest = JSON.parse(read('../package.json'));
  assert.equal(manifest.displayName, 'Iron Language');
  assert.equal(manifest.description, 'Basic language support for the Iron programming language. ' +
    'IntelliSense, Debugging, linting, formatting, unit tests, and more');
  assert.equal(manifest.contributes.configuration.title, 'Iron');
  // The Command Palette shows "<category>: <title>": one prefix, and no two commands alike.
  const shown = manifest.contributes.commands.map(({ category, title }) => {
    assert.equal(category, 'Iron', title);
    assert.doesNotMatch(title, /^Iron\b.*:|LSP/, title);
    return category + ': ' + title;
  });
  assert.equal(new Set(shown).size, shown.length, shown.join(', '));
  assert.ok(shown.includes('Iron: Diagnose'));
  // What the description promises is in the package: tests run from the editor.
  for (const command of ['iron.runTest', 'iron.debugTest'])
    assert.ok(manifest.contributes.commands.some(entry => entry.command === command), command);
  // The old name is gone from what a user reads, except in the history of the changelog.
  assert.doesNotMatch(read('../package.json'), /Iron LSP/);
  assert.doesNotMatch(read('../src/diagnose.ts'), /Iron LSP/);
  assert.doesNotMatch(read('../README.md'), /Iron LSP/);
  assert.match(read('../README.md'), /^# Iron Language for Visual Studio Code\n/);
  for (const feature of ['IntelliSense', 'Debugging', 'Linting', 'Formatting', 'Unit tests'])
    assert.ok(read('../README.md').includes('- **' + feature + '**'), feature);
  assert.match(read('../CHANGELOG.md'), /^# Iron Language: VS Code extension changelog\n/);
  assert.match(read('../../../INSTALL.md'), /search \*\*Iron Language\*\* \(publisher\s+`IronLanguage`\)/);
});

test('the icon is the site\'s Fe mark: a PNG the Marketplace takes, drawn without a font', () => {
  const png = readFileSync(new URL('../icon.png', import.meta.url));
  assert.equal(png.subarray(0, 8).toString('hex'), '89504e470d0a1a0a');
  // IHDR: width and height. The Marketplace wants at least 128x128.
  assert.deepEqual([png.readUInt32BE(16), png.readUInt32BE(20)], [256, 256]);
  const manifest = JSON.parse(readFileSync(new URL('../package.json', import.meta.url), 'utf8'));
  assert.equal(manifest.icon, 'icon.png');
  // The same drawing for VS Code and Zed, in the colours of docs/site's LogoMark.
  const svg = readFileSync(new URL('../icon.svg', import.meta.url), 'utf8');
  assert.equal(readFileSync(new URL('../../zed/icon.svg', import.meta.url), 'utf8'), svg);
  assert.match(svg, /<rect [^>]*fill="#e8590c"/);
  assert.match(svg, /<path fill="#161513" d="M/);
  assert.doesNotMatch(svg, /<text|font-family/);
});
