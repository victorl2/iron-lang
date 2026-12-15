// What publish-plan.mjs lets .github/workflows/publish-extension.yml upload.
// Runs before every `npm run package`.
import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { test } from 'node:test';
import { answer, compare, identity, packages, plan } from '../publish-plan.mjs';

const targets = ['linux-x64', 'darwin-arm64', 'darwin-x64', 'win32-x64'];
const listed = (version, ...platforms) => platforms.map(targetPlatform => ({ version, targetPlatform }));

test('versions compare by their numbers', () => {
  assert.equal(compare('8.0.0', '8.0.0'), 0);
  assert.equal(compare('8.10.0', '8.9.0'), 1);
  assert.equal(compare('8.0.9', '8.1.0'), -1);
  assert.equal(compare('10.0.0', '9.9.9'), 1);
  assert.throws(() => compare('8.0.0-alpha', '8.0.0'));
});

test('a version higher than every listed one is uploaded for all four targets', () => {
  const result = plan('8.1.0', targets, [...listed('8.0.0', ...targets), ...listed('7.0.0', 'linux-x64')]);
  assert.deepEqual(result, { highest: '8.0.0', upload: targets, skip: [] });
});

test('a rerun uploads only the targets the highest listed version does not have', () => {
  assert.deepEqual(plan('8.1.0', targets, [...listed('8.1.0', 'linux-x64', 'win32-x64'), ...listed('8.0.0', ...targets)]),
    { highest: '8.1.0', upload: ['darwin-arm64', 'darwin-x64'], skip: ['linux-x64', 'win32-x64'] });
  assert.deepEqual(plan('8.1.0', targets, listed('8.1.0', ...targets)), { highest: '8.1.0', upload: [], skip: targets });
});

test('a version that is not the highest is refused, even for a target it does not have', () => {
  assert.throws(() => plan('8.0.0', targets, [...listed('8.1.0', 'linux-x64'), ...listed('8.0.0', 'linux-x64')]), /not higher than 8\.1\.0/);
  assert.throws(() => plan('7.9.9', targets, listed('8.0.0', ...targets)), /not higher/);
});

test('an extension that is not listed, has no version or has a universal package of the version is refused', () => {
  assert.throws(() => plan('8.0.0', targets, undefined), /first upload is made by hand/);
  assert.throws(() => plan('8.0.0', targets, []), /without any version/);
  assert.throws(() => plan('8.0.0', targets, [{ version: '8.0.0' }]), /universal/);
});

test('the Marketplace answer is read for this extension only, whatever its capitals', () => {
  const entry = { publisher: { publisherName: 'IronLanguage' }, extensionName: 'iron-lsp', versions: listed('8.0.0', 'linux-x64') };
  assert.deepEqual(answer({ results: [{ extensions: [entry] }] }), entry.versions);
  assert.deepEqual(answer({ results: [{ extensions: [entry] }] }, 'ironlanguage.IRON-LSP'), entry.versions);
  assert.equal(answer({ results: [{ extensions: [] }] }), undefined);
  assert.equal(answer({ results: [{ extensions: [{ ...entry, publisher: { publisherName: 'other' } }] }] }), undefined);
  assert.throws(() => answer({}), /cannot be read/);
  assert.throws(() => answer({ results: [{ extensions: [{ ...entry, versionsTruncated: true }] }] }), /complete list/);
  assert.throws(() => answer({ results: [{ extensions: [{ ...entry, versions: undefined }] }] }), /complete list/);
});

const manifest = (target, { publisher = 'IronLanguage', version = '8.0.0', preRelease = true } = {}) =>
  `<PackageManifest><Metadata><Identity Language="en-US" Id="iron-lsp" Version="${version}" Publisher="${publisher}" TargetPlatform="${target}"/>` +
  `<Properties>${preRelease ? '<Property Id="Microsoft.VisualStudio.Code.PreRelease" Value="true" />' : ''}</Properties></Metadata></PackageManifest>`;

test('a package says who it is in its manifest', () => {
  assert.deepEqual(identity(manifest('linux-x64')),
    { publisher: 'IronLanguage', name: 'iron-lsp', version: '8.0.0', target: 'linux-x64', preRelease: true });
  assert.equal(identity(manifest('linux-x64', { preRelease: false })).preRelease, false);
});

test('only the four packages of the tag, each matching its checksum and the tag, are accepted', () => {
  const directory = mkdtempSync(join(tmpdir(), 'iron-plan-'));
  try {
    // The file's content stands for the manifest it would hold.
    const write = (target, options, name = `iron-lsp-${target}-8.0.0.vsix`) => {
      const text = manifest(target, options);
      writeFileSync(join(directory, name), text);
      writeFileSync(join(directory, name + '.sha256'), createHash('sha256').update(text).digest('hex') + '  ' + name + '\n');
    };
    const read = (file) => readFileSync(file, 'utf8');
    const check = (tag = 'v8.0.0-alpha') => packages(tag, directory, read);
    for (const target of targets.slice(1)) write(target);
    assert.throws(() => check(), /Expected exactly/, 'three packages');
    write('linux-x64');
    assert.deepEqual(Object.keys(check().files).sort(), [...targets].sort());
    assert.equal(check().version, '8.0.0');
    assert.throws(() => check('v8.0.0'), /preRelease is true/, 'a pre-release package for a tag without a suffix');
    assert.throws(() => check('v8.1.0-alpha'), /Expected exactly/, 'the packages of another tag');
    assert.throws(() => check('v8.0.0-alpha.dev.3+g1234567'), /development build/);
    assert.throws(() => check('dev'), /Not a release tag/);
    write('linux-x64', { publisher: 'iron-lang' });
    assert.throws(() => check(), /publisher is iron-lang/);
    write('linux-x64', { version: '8.0.1' });
    assert.throws(() => check(), /version is 8\.0\.1/);
    write('darwin-x64', {}, 'iron-lsp-linux-x64-8.0.0.vsix');
    assert.throws(() => check(), /target is darwin-x64/);
    write('linux-x64');
    writeFileSync(join(directory, 'iron-lsp-linux-x64-8.0.0.vsix.sha256'), '0'.repeat(64) + '  iron-lsp-linux-x64-8.0.0.vsix\n');
    assert.throws(() => check(), /SHA-256/);
    write('linux-x64');
    write('linux-x64', {}, 'iron-lsp-linux-arm64-8.0.0.vsix');
    assert.throws(() => check(), /Expected exactly/, 'a fifth package');
  } finally {
    rmSync(directory, { recursive: true, force: true });
  }
});
