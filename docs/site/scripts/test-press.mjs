// Check every loop setting with the released Iron compiler. Run from docs/site
// with node scripts/test-press.mjs /path/to/iron.
import assert from 'node:assert/strict';
import {execFileSync} from 'node:child_process';
import {mkdtempSync, readFileSync, rmSync, writeFileSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join, resolve} from 'node:path';

const iron = process.argv[2] ? resolve(process.argv[2]) : 'iron';
const sample = readFileSync('content/samples/press.iron', 'utf8');
const dir = mkdtempSync(join(tmpdir(), 'iron-billets-'));
try {
  for (const stride of [1, 2, 3, 4]) {
    const code = sample.replace('val stride = 2', 'val stride = ' + stride);
    writeFileSync(join(dir, 'press.iron'), code);
    const actual = execFileSync(iron, ['run', 'press.iron'], {cwd: dir, encoding: 'utf8'});
    let expected = '';
    for (let billet = stride; billet <= 8; billet += stride) expected += 'Stamp ' + billet + '\n';
    assert.equal(actual.replaceAll('\r\n', '\n'), expected);
    console.log('PASS stride', stride);
  }
} finally {
  rmSync(dir, {recursive: true, force: true});
}
