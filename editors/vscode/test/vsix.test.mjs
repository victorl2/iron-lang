// The identity check of the development channel (src/vsix.ts, #2004): a VSIX
// is read for the extension it is, and anything that cannot be read is an
// error. Runs before every `npm run package`.
import assert from 'node:assert/strict';
import { mkdtempSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';
import { after, before, test } from 'node:test';
import { deflateRawSync } from 'node:zlib';
import { build } from 'esbuild';
import { createVSIX } from '@vscode/vsce';

const scratch = mkdtempSync(join(tmpdir(), 'iron-vsix-test-'));
let vsixIdentity, sameExtension;

before(async () => {
  // src/vsix.ts imports only node modules: compile it on its own.
  const outfile = join(scratch, 'vsix.mjs');
  await build({ entryPoints: [fileURLToPath(new URL('../src/vsix.ts', import.meta.url))], bundle: true,
    platform: 'node', format: 'esm', outfile, logLevel: 'error' });
  ({ vsixIdentity, sameExtension } = await import(pathToFileURL(outfile).href));
});
after(() => rmSync(scratch, { recursive: true, force: true }));

// A package made by vsce itself, as the release builds them.
async function packaged(publisher) {
  const dir = mkdtempSync(join(scratch, 'ext-'));
  writeFileSync(join(dir, 'package.json'), JSON.stringify({
    name: 'iron-lsp', publisher, version: '8.0.0', engines: { vscode: '^1.92.0' },
    repository: 'https://github.com/victorl2/iron-lang', license: 'MIT',
  }));
  writeFileSync(join(dir, 'README.md'), '# Test\n');
  writeFileSync(join(dir, 'LICENSE'), 'MIT\n');
  const packagePath = join(dir, 'test.vsix');
  await createVSIX({ cwd: dir, packagePath, dependencies: false, allowMissingRepository: true });
  return packagePath;
}

// A zip archive written by hand: entries stored (0) or deflated (8), with the
// sizes in the local header or, as with a data descriptor, only in the
// central directory.
function zip(entries, { descriptor = false } = {}) {
  const locals = [], centrals = [];
  let offset = 0;
  for (const { name, data, method = 8 } of entries) {
    const body = method === 8 ? deflateRawSync(data) : data;
    const nameBytes = Buffer.from(name, 'latin1');
    const local = Buffer.alloc(30);
    local.writeUInt32LE(0x04034b50, 0);
    local.writeUInt16LE(20, 4);
    local.writeUInt16LE(descriptor ? 8 : 0, 6);
    local.writeUInt16LE(method, 8);
    local.writeUInt32LE(descriptor ? 0 : body.length, 18);
    local.writeUInt32LE(descriptor ? 0 : data.length, 22);
    local.writeUInt16LE(nameBytes.length, 26);
    const trailer = descriptor ? Buffer.alloc(16) : Buffer.alloc(0);
    if (descriptor) {
      trailer.writeUInt32LE(0x08074b50, 0);
      trailer.writeUInt32LE(body.length, 8);
      trailer.writeUInt32LE(data.length, 12);
    }
    const central = Buffer.alloc(46);
    central.writeUInt32LE(0x02014b50, 0);
    central.writeUInt16LE(20, 4);
    central.writeUInt16LE(20, 6);
    central.writeUInt16LE(descriptor ? 8 : 0, 8);
    central.writeUInt16LE(method, 10);
    central.writeUInt32LE(body.length, 20);
    central.writeUInt32LE(data.length, 24);
    central.writeUInt16LE(nameBytes.length, 28);
    central.writeUInt32LE(offset, 42);
    locals.push(local, nameBytes, body, trailer);
    centrals.push(central, nameBytes);
    offset += local.length + nameBytes.length + body.length + trailer.length;
  }
  const cd = Buffer.concat(centrals);
  const end = Buffer.alloc(22);
  end.writeUInt32LE(0x06054b50, 0);
  end.writeUInt16LE(entries.length, 8);
  end.writeUInt16LE(entries.length, 10);
  end.writeUInt32LE(cd.length, 12);
  end.writeUInt32LE(offset, 16);
  return Buffer.concat([...locals, cd, end]);
}

const manifest = (identity) => Buffer.from(`<?xml version="1.0" encoding="utf-8"?>
<PackageManifest Version="2.0.0" xmlns="http://schemas.microsoft.com/developer/vsx-schema/2011">
  <Metadata>
    ${identity}
    <DisplayName>Iron Language</DisplayName>
  </Metadata>
</PackageManifest>
`);
const identity = '<Identity Language="en-US" Id="iron-lsp" Version="8.0.1" Publisher="IronLanguage" TargetPlatform="linux-x64"/>';

function file(name, bytes) {
  const path = join(scratch, name);
  writeFileSync(path, bytes);
  return path;
}

test('a package made by vsce is read for its publisher and name', async () => {
  const ours = await vsixIdentity(await packaged('IronLanguage'));
  assert.deepEqual(ours, { publisher: 'IronLanguage', name: 'iron-lsp' });
  assert.equal(sameExtension(`${ours.publisher}.${ours.name}`, 'ironlanguage.iron-lsp'), true);
  assert.equal(sameExtension(`${ours.publisher}.${ours.name}`, 'IronLanguage.iron-lsp'), true);

  const other = await vsixIdentity(await packaged('iron-lang'));
  assert.deepEqual(other, { publisher: 'iron-lang', name: 'iron-lsp' });
  assert.equal(sameExtension(`${other.publisher}.${other.name}`, 'IronLanguage.iron-lsp'), false);
});

test('identifiers are compared whole and without case', () => {
  assert.equal(sameExtension('IRONLANGUAGE.IRON-LSP', 'ironlanguage.iron-lsp'), true);
  assert.equal(sameExtension('IronLanguage.iron-lsp-dev', 'IronLanguage.iron-lsp'), false);
  assert.equal(sameExtension('IronLanguag.eiron-lsp', 'IronLanguage.iron-lsp'), false);
});

test('stored and deflated entries, with or without a data descriptor, are read', async () => {
  const other = { name: 'extension/package.json', data: Buffer.from('{}') };
  for (const method of [0, 8]) {
    for (const descriptor of [false, true]) {
      const bytes = zip([other, { name: 'extension.vsixmanifest', data: manifest(identity), method }], { descriptor });
      assert.deepEqual(await vsixIdentity(file(`m${method}-${descriptor}.vsix`, bytes)),
        { publisher: 'IronLanguage', name: 'iron-lsp' });
    }
  }
});

test('a file that is not a readable package is refused, and the error names it', async () => {
  const good = zip([{ name: 'extension.vsixmanifest', data: manifest(identity) }]);
  const cases = {
    'truncated.vsix': [good.subarray(0, good.length - 10), /no end of central directory/],
    'empty.vsix': [Buffer.alloc(0), /no end of central directory/],
    'no-manifest.vsix': [zip([{ name: 'extension/package.json', data: Buffer.from('{}') }]), /no extension\.vsixmanifest/],
    'nested.vsix': [zip([{ name: 'extension/extension.vsixmanifest', data: manifest(identity) }]), /no extension\.vsixmanifest/],
    'no-identity.vsix': [zip([{ name: 'extension.vsixmanifest', data: manifest('') }]), /0 <Identity> elements/],
    'two-identities.vsix': [zip([{ name: 'extension.vsixmanifest', data: manifest(identity + identity) }]), /2 <Identity> elements/],
    'no-publisher.vsix': [zip([{ name: 'extension.vsixmanifest', data: manifest('<Identity Id="iron-lsp" Version="8.0.1"/>') }]), /no Publisher/],
    'two-manifests.vsix': [zip([{ name: 'extension.vsixmanifest', data: manifest(identity) },
      { name: 'extension.vsixmanifest', data: manifest(identity) }]), /two entries/],
  };
  // Another compression method.
  const bzip = Buffer.from(good);
  bzip.writeUInt16LE(12, bzip.readUInt32LE(bzip.length - 6) + 10);
  cases['method.vsix'] = [bzip, /compression method 12/];
  // Deflated data that is not deflate.
  const garbage = zip([{ name: 'extension.vsixmanifest', data: Buffer.from('not deflated at all'), method: 0 }]);
  garbage.writeUInt16LE(8, garbage.readUInt32LE(garbage.length - 6) + 10);
  cases['inflate.vsix'] = [garbage, /does not inflate|bytes, its entry says/];
  // The central directory points outside the file.
  const outside = Buffer.from(good);
  outside.writeUInt32LE(0x7fffffff, outside.readUInt32LE(outside.length - 6) + 42);
  cases['outside.vsix'] = [outside, /broken local header|outside the file/];

  for (const [name, [bytes, why]] of Object.entries(cases)) {
    await assert.rejects(vsixIdentity(file(name, bytes), `iron-lsp-linux-x86_64.vsix (${name})`),
      error => error.message.startsWith(`iron-lsp-linux-x86_64.vsix (${name}) cannot be read as a VSIX: `) && why.test(error.message),
      name);
  }
});
