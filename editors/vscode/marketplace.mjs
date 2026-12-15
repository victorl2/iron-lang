// The version a VSIX carries, from the Iron version of the server it bundles.
// docs/versioning.md states the rule; docs/dev/vscode-marketplace.md the reasons.
//
// The Marketplace accepts only MAJOR.MINOR.PATCH, and a number can never be
// uploaded twice. A tagged release therefore carries the numbers of its tag,
// and the pre-release tag becomes the Marketplace's pre-release flag. A
// development build is never uploaded: it keeps its development number and
// commit, so equal-number rebuilds stay distinct in VS Code.
//
// A repackaging is a new package of a release that is already on the
// Marketplace: the same ironls and standard library, another extension (an
// icon, a README, a fix in the extension's own code). It takes the next patch
// number, and is recorded here before it is built: Iron release -> how many
// repackagings it has. The Iron release that follows takes numbers above them.
export const repackagings = {
  '8.0.0-alpha': 1,   // 8.0.1: the icon is the site's Fe mark
};

const release = /^(\d+)\.(\d+)\.(\d+)(-[0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*)?$/;

// repackaging: which package of the release, 0 for the one made with it.
// Default: the latest one recorded.
export function packageVersion(iron, repackaging) {
  const dev = /^(\d+\.\d+\.\d+(?:-[0-9A-Za-z.-]+)?)[.-]dev\.(\d+)\+g([0-9a-f]{7,64})$/.exec(iron);
  if (dev) {
    if (repackaging) throw new Error('A development build has no repackaging ' + repackaging + ': ' + iron);
    return { version: iron.replace('+g', '.g'), preRelease: false, marketplace: false, repackaging: 0 };
  }
  const match = release.exec(iron);
  if (!match || /[.-]dev\.\d/.test(iron)) throw new Error('Not an Iron release or development version: ' + iron);
  const [major, minor, patch] = match.slice(1, 4).map(Number);
  for (const [other, count] of Object.entries(repackagings)) {
    const [otherMajor, otherMinor, otherPatch] = release.exec(other).slice(1, 4).map(Number);
    if (other !== iron && major === otherMajor && minor === otherMinor && patch >= otherPatch && patch <= otherPatch + count)
      throw new Error(`${major}.${minor}.${patch} is on the Marketplace as a package of Iron ${other}: ` +
        `the release after it takes ${major}.${minor}.${otherPatch + count + 1} or higher`);
  }
  const recorded = repackagings[iron] ?? 0;
  const which = repackaging ?? recorded;
  if (!Number.isInteger(which) || which < 0 || which > recorded)
    throw new Error(`Iron ${iron} has ${recorded} repackaging${recorded === 1 ? '' : 's'} in editors/vscode/marketplace.mjs, ` +
      `so there is no repackaging ${which}: record it there first`);
  return { version: `${major}.${minor}.${patch + which}`, preRelease: Boolean(match[4]), marketplace: true, repackaging: which };
}

// The Marketplace publisher, exactly as its management page spells it. The ID
// is permanent and the Marketplace refuses a package that names another.
// Lookups ignore case; VS Code writes installed directories in lower case.
export const publisher = 'IronLanguage';
export const extensionId = publisher + '.iron-lsp';

// vsce target -> the platform name of Iron's release assets.
export const platforms = {
  'linux-x64': 'linux-x86_64',
  'darwin-arm64': 'macos-arm64',
  'darwin-x64': 'macos-x86_64',
  'win32-x64': 'windows-x86_64',
};
