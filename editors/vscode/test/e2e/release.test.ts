import * as assert from 'node:assert/strict';
import * as fs from 'node:fs/promises';
import * as os from 'node:os';
import * as path from 'node:path';
import { installVerified, installedBuild } from '../../src/installation';
import { buildOrder, parseBuild, probe } from '../../src/version';
import { allowedRedirect, endpoint, manifestURL, parseManifest, platformName } from '../../src/release';

suite('Development release metadata', () => {
  const commit = '12345678'.repeat(5);
  const version = '6.0.0-alpha.dev.12+g12345678';
  const valid = { version, commit, date: '2026-12-11', assets: [] as unknown[] };

  test('orders the base and development number numerically before comparing commits', () => {
    const v = parseBuild(version);
    assert.equal(v.version, version);
    assert.equal(v.base, '6.0.0-alpha');
    assert.ok(buildOrder(v, parseBuild(version.replace('.12+', '.9+'))) > 0);
    assert.ok(buildOrder(v, parseBuild('6.0.0-beta')) < 0);
    assert.ok(buildOrder(parseBuild('6.10.0'), parseBuild('6.9.0')) > 0);
    assert.equal(parseBuild('6.0.1-dev.3+g12345678').base, '6.0.0');
    assert.equal(buildOrder({ ...v, commit }, v), 0);
    assert.ok(buildOrder({ ...v, commit: 'a'.repeat(40) }, v) > 0);
  });

  test('validates the complete manifest before selecting an asset', () => {
    const a = { name: 'iron-lsp-linux-x86_64.vsix', size: 1, sha256: 'a'.repeat(64) };
    const parse = (change: object) => parseManifest(JSON.stringify({ ...valid, ...change }));
    assert.deepEqual(parse({ assets: [a] }).assets.get(a.name), a);
    for (const change of [{ commit: '0'.repeat(40) }, { version: '../unsafe' }, { assets: [a, a] },
      { assets: [{ ...a, name: '../iron' }] }, { assets: [{ ...a, size: -1 }] },
      { assets: [{ ...a, sha256: 'abc' }] }]) assert.throws(() => parse(change));
  });

  test('keeps build metadata when a legacy executable reports only text', async function () {
    if (process.platform === 'win32') this.skip();
    const dir = await fs.mkdtemp(path.join(os.tmpdir(), 'iron-version-'));
    try {
      const file = path.join(dir, 'ironls');
      await fs.writeFile(file, '#!/bin/sh\n[ "$2" = "--json" ] && exit 1\necho "ironls ' + version + '"\n', { mode: 0o755 });
      assert.deepEqual(probe(file, 'ironls'), parseBuild(version));
    } finally { await fs.rm(dir, { recursive: true, force: true }); }
  });

  test('two windows checking the same installed build can only commit one installation', async () => {
    const storage = await fs.mkdtemp(path.join(os.tmpdir(), 'iron-install-'));
    try {
      const update = async (candidate: string) => {
        const stage = await fs.mkdtemp(path.join(storage, 'stage-'));
        return installVerified(storage, stage, undefined, parseBuild(candidate), async () => {});
      };
      const results = await Promise.allSettled([update(version), update(version.replace('.12+', '.13+'))]);
      assert.equal(results.filter(r => r.status === 'fulfilled').length, 1);
      const previous = await installedBuild(storage);
      assert.ok(previous);
      await assert.rejects(installVerified(storage, await fs.mkdtemp(path.join(storage, 'retry-')), previous, parseBuild('7.0.0'), async () => {
        throw new Error('installation failed');
      }));
      assert.deepEqual(await installedBuild(storage), previous);
    } finally { await fs.rm(storage, { recursive: true, force: true }); }
  });

  test('restricts production and loopback redirects to their own trust boundaries', () => {
    const prod = endpoint('');
    assert.equal(prod.href, manifestURL);
    assert.throws(() => endpoint('https://example.org/test'));
    assert.throws(() => endpoint('http://localhost.example.org/test'));
    const local = endpoint('http://127.0.0.1:4132/manifest.json');
    assert.ok(allowedRedirect(new URL('/asset', local), local));
    assert.ok(!allowedRedirect(new URL('http://127.0.0.1:9999/asset'), local));
    assert.ok(allowedRedirect(new URL('https://release-assets.githubusercontent.com/blob'), prod));
    for (const url of ['http://release-assets.githubusercontent.com/x', 'https://release-assets.githubusercontent.com.example/x',
      'https://github.com/other/repo', 'https://user@release-assets.githubusercontent.com/x', 'https://127.0.0.1/x'])
      assert.ok(!allowedRedirect(new URL(url), prod));
    assert.equal(platformName('darwin', 'arm64'), 'macos-arm64');
    assert.equal(platformName('win32', 'x64'), 'windows-x86_64');
  });
});
