// The version a VSIX carries, from the Iron version of the server it bundles.
// docs/versioning.md states the rule; docs/dev/vscode-marketplace.md the reasons.
//
// The Marketplace accepts only MAJOR.MINOR.PATCH, and a number can never be
// uploaded twice. A tagged release therefore carries the numbers of its tag,
// and the pre-release tag becomes the Marketplace's pre-release flag. A
// development build is never uploaded: it keeps its development number and
// commit, so equal-number rebuilds stay distinct in VS Code.
export function packageVersion(iron) {
  const dev = /^(\d+\.\d+\.\d+(?:-[0-9A-Za-z.-]+)?)[.-]dev\.(\d+)\+g([0-9a-f]{7,64})$/.exec(iron);
  if (dev) return { version: iron.replace('+g', '.g'), preRelease: false, marketplace: false };
  const release = /^(\d+\.\d+\.\d+)(-[0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*)?$/.exec(iron);
  if (!release || /[.-]dev\.\d/.test(iron)) throw new Error('Not an Iron release or development version: ' + iron);
  return { version: release[1], preRelease: Boolean(release[2]), marketplace: true };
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
