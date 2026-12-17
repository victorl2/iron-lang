// Reads which extension a VSIX file is, without installing it: the Publisher
// and Id of the <Identity> element in its extension.vsixmanifest. The
// development channel (updates.ts) refuses a file that is not the extension
// that is running, since VS Code would install it beside it as a second
// extension (#2004).
//
// A VSIX is a zip archive. This reads only what vsce writes: entries stored
// or deflated, no zip64, no encryption. Anything else, or anything out of
// place, is an error, so a file that cannot be read is refused, never
// installed. Node modules only: this is tested without an editor.
import * as fs from 'node:fs/promises';
import * as path from 'node:path';
import * as zlib from 'node:zlib';

export interface VsixIdentity { publisher: string; name: string }

const MANIFEST = 'extension.vsixmanifest';
const MAX_FILE = 64 * 1024 * 1024;
const MAX_MANIFEST = 1024 * 1024;
const EOCD = 0x06054b50;
const CENTRAL = 0x02014b50;
const LOCAL = 0x04034b50;

export async function vsixIdentity(file: string, label = path.basename(file)): Promise<VsixIdentity> {
  const fail = (why: string): never => { throw new Error(`${label} cannot be read as a VSIX: ${why}`); };
  const { size } = await fs.stat(file);
  if (size > MAX_FILE) fail(`larger than ${MAX_FILE} bytes`);
  const data = await fs.readFile(file);
  return identityOf(manifestOf(data, fail), fail);
}

function manifestOf(data: Buffer, fail: (why: string) => never): string {
  // End of central directory: 22 bytes and a comment of at most 65535 bytes,
  // which must end exactly at the end of the file.
  let eocd = -1;
  for (let at = data.length - 22; at >= Math.max(0, data.length - 22 - 0xffff); at--) {
    if (data.readUInt32LE(at) === EOCD && at + 22 + data.readUInt16LE(at + 20) === data.length) { eocd = at; break; }
  }
  if (eocd < 0) fail('no end of central directory');
  const disk = data.readUInt16LE(eocd + 4), cdDisk = data.readUInt16LE(eocd + 6);
  const count = data.readUInt16LE(eocd + 10), cdSize = data.readUInt32LE(eocd + 12), cdStart = data.readUInt32LE(eocd + 16);
  if (disk !== 0 || cdDisk !== 0) fail('a multi-part archive');
  if (count === 0xffff || cdSize === 0xffffffff || cdStart === 0xffffffff) fail('a zip64 archive');
  if (cdStart + cdSize > eocd) fail('central directory outside the file');

  let found: { method: number; compressed: number; size: number; local: number } | undefined;
  let at = cdStart;
  for (let i = 0; i < count; i++) {
    if (at + 46 > cdStart + cdSize || data.readUInt32LE(at) !== CENTRAL) fail('broken central directory');
    const flags = data.readUInt16LE(at + 8), method = data.readUInt16LE(at + 10);
    const compressed = data.readUInt32LE(at + 20), size = data.readUInt32LE(at + 24);
    const nameLength = data.readUInt16LE(at + 28), extra = data.readUInt16LE(at + 30), comment = data.readUInt16LE(at + 32);
    const local = data.readUInt32LE(at + 42);
    const end = at + 46 + nameLength + extra + comment;
    if (end > cdStart + cdSize) fail('broken central directory');
    if (data.toString('latin1', at + 46, at + 46 + nameLength) === MANIFEST) {
      if (found) fail(`two entries ${MANIFEST}`);
      if (flags & 1) fail(`${MANIFEST} is encrypted`);
      if (compressed === 0xffffffff || size === 0xffffffff || local === 0xffffffff) fail('a zip64 entry');
      found = { method, compressed, size, local };
    }
    at = end;
  }
  if (!found) fail(`no ${MANIFEST}`);
  const entry = found!;
  if (entry.size > MAX_MANIFEST) fail(`${MANIFEST} larger than ${MAX_MANIFEST} bytes`);

  // The local header gives where the data starts; the sizes come from the
  // central directory, since with a data descriptor the local ones are zero.
  const local = entry.local;
  if (local + 30 > cdStart || data.readUInt32LE(local) !== LOCAL) fail(`broken local header of ${MANIFEST}`);
  const start = local + 30 + data.readUInt16LE(local + 26) + data.readUInt16LE(local + 28);
  if (start + entry.compressed > cdStart) fail(`${MANIFEST} outside the file`);
  const raw = data.subarray(start, start + entry.compressed);
  let bytes: Buffer;
  if (entry.method === 0) bytes = raw;
  else if (entry.method === 8) {
    try { bytes = zlib.inflateRawSync(raw, { maxOutputLength: MAX_MANIFEST }); }
    catch (error) { return fail(`${MANIFEST} does not inflate (${error instanceof Error ? error.message : String(error)})`); }
  } else return fail(`${MANIFEST} uses compression method ${entry.method}`);
  if (bytes.length !== entry.size) fail(`${MANIFEST} has ${bytes.length} bytes, its entry says ${entry.size}`);
  return bytes.toString('utf8');
}

function identityOf(manifest: string, fail: (why: string) => never): VsixIdentity {
  const elements = manifest.match(/<Identity\b[^>]*>/g) ?? [];
  if (elements.length !== 1) fail(`${elements.length} <Identity> elements in ${MANIFEST}`);
  const attribute = (key: string): string => {
    const match = new RegExp(`\\s${key}\\s*=\\s*(?:"([^"]*)"|'([^']*)')`).exec(elements[0]);
    const value = match ? (match[1] ?? match[2]) : '';
    return value || fail(`<Identity> has no ${key}`);
  };
  return { publisher: attribute('Publisher'), name: attribute('Id') };
}

// Extension identifiers (`publisher.name`) are compared without case, as VS
// Code and the Marketplace do; VS Code writes them in lower case.
export function sameExtension(a: string, b: string): boolean {
  return a.toLowerCase() === b.toLowerCase();
}
