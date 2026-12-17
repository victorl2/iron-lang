import {Code} from '@astryxdesign/core/Code';
import {List, ListItem} from '@astryxdesign/core/List';
import {Section} from '@astryxdesign/core/Section';
import {VStack} from '@astryxdesign/core/Stack';
import {Heading, Text} from '@astryxdesign/core/Text';
import {EditorIcon} from '../components/EditorIcon';
import {Ledger, type LedgerRow} from '../components/Ledger';
import {PageSection} from '../components/PageSection';
import {SiteShell} from '../components/SiteShell';
import {GITHUB_REPO, type PageMeta} from '../site';

export const meta: PageMeta = {
  title: 'Iron LSP: editor support',
  description:
    "Iron's official Language Server Protocol implementation. Diagnostics, hover, goto-definition, completion, rename, formatting and debugging for VS Code, Neovim, and Zed.",
  path: '/lsp/',
};


const FEATURES: LedgerRow[] = [
  {
    title: 'Diagnostics',
    body: (
      <>
        Lex, parse, and type errors as you type. Same error codes and spans as <Code size="inherit">ironc check</Code>,
        byte-identical.
      </>
    ),
  },
  {
    title: 'Hover & Goto Definition',
    body: 'Type and signature info on hover. Jump to the definition of any identifier: functions, methods, fields, enum variants.',
  },
  {
    title: 'Completion',
    body: "In-scope identifier completion. Method completion on a value’s type. Module-qualified completion for stdlib symbols.",
  },
  {
    title: 'Document & Workspace Symbols',
    body: (
      <>
        Outline view per file. Workspace-wide symbol search across every <Code size="inherit">.iron</Code> file in the project.
      </>
    ),
  },
  {
    title: 'References & Rename',
    body: "Find every reader of a symbol. Safe project-wide rename that won’t touch shadowed names or unrelated identifiers.",
  },
  {
    title: 'Type Hierarchy & Code Actions',
    body: (
      <>
        Walk supertypes and subtypes for any object, and callers and callees of a function. Quick fixes for common
        diagnostics. Formatting with the formatter of <Code size="inherit">iron fmt</Code>.
      </>
    ),
  },
  {
    title: 'Run, Test & Debug',
    body: (
      <>
        Run and Debug actions above <Code size="inherit">main</Code> and above each test block. Debugging goes
        through <Code size="inherit">iron dap</Code>, on LLDB or GDB 14 or newer; <Code size="inherit">iron debug --check</Code>{' '}
        tells whether the debugger is ready.
      </>
    ),
  },
];

const EDITORS: LedgerRow[] = [
  {
    title: 'VS Code',
    icon: <EditorIcon editor="vscode" />,
    body: (
      <>
        In the Marketplace as “Iron Language”: search for it in the Extensions view and choose Install Pre-Release
        Version, or run <Code size="inherit">code --install-extension IronLanguage.iron-lsp --pre-release</Code>. While
        Iron is an alpha every version there is a pre-release. VS Code picks the package for the machine it runs on,{' '}
        <Code size="inherit">linux-x64</Code>, <Code size="inherit">darwin-arm64</Code>,{' '}
        <Code size="inherit">darwin-x64</Code> or <Code size="inherit">win32-x64</Code>, with{' '}
        <Code size="inherit">ironls</Code> and the standard library inside. Each release also carries them as{' '}
        <Code size="inherit">{'iron-lsp-<platform>-<version>.vsix'}</Code> for an install from a file. Editing works
        offline; running and debugging need the Iron CLI.
      </>
    ),
    link: ['Iron Language in the Marketplace', 'https://marketplace.visualstudio.com/items?itemName=IronLanguage.iron-lsp'],
  },
  {
    title: 'Neovim',
    icon: <EditorIcon editor="neovim" />,
    body: (
      <>
        Neovim 0.11.3 or newer: the built-in LSP client with the configuration in{' '}
        <Code size="inherit">editors/neovim</Code>. Put that directory on the runtime path, call{' '}
        <Code size="inherit">vim.lsp.enable('ironls')</Code>, and have <Code size="inherit">ironls</Code> on your PATH.
      </>
    ),
    link: ['Neovim setup', `${GITHUB_REPO}/tree/main/editors/neovim`],
  },
  {
    title: 'Zed',
    icon: <EditorIcon editor="zed" />,
    body: (
      <>
        Not in the Zed registry yet: install <Code size="inherit">editors/zed</Code> as a dev extension (Extensions, then
        Install Dev Extension). It runs the <Code size="inherit">ironls</Code> of your settings or your PATH, and otherwise
        downloads the one of the latest release and verifies its SHA-256.
      </>
    ),
    link: ['Zed extension', `${GITHUB_REPO}/tree/main/editors/zed`],
  },
];

const CONFIGURATION: LedgerRow[] = [
  {
    title: (
      <>
        Use a custom <Code size="inherit">ironls</Code> binary
      </>
    ),
    body: (
      <VStack gap={2}>
        <Text type="supporting" color="secondary">
          If you’ve built <Code size="inherit">ironls</Code> locally and want your editor to use it instead of the bundled or
          downloaded one, set the path override:
        </Text>
        <List listStyle="disc" density="compact">
          <ListItem
            label={
              <Text type="supporting" color="secondary">
                <Text weight="semibold">VS Code</Text>: <Code size="inherit">"iron.languageServer.path"</Code> in{' '}
                <Code size="inherit">settings.json</Code>
              </Text>
            }
          />
          <ListItem
            label={
              <Text type="supporting" color="secondary">
                <Text weight="semibold">Neovim</Text>:{' '}
                <Code size="inherit">{"vim.lsp.config('ironls', { cmd = { '/path/to/ironls' } })"}</Code>
              </Text>
            }
          />
          <ListItem
            label={
              <Text type="supporting" color="secondary">
                <Text weight="semibold">Zed</Text>:{' '}
                <Code size="inherit">{'"lsp": { "iron-lsp": { "binary": { "path": "/path/to/ironls" } } }'}</Code>
              </Text>
            }
          />
        </List>
      </VStack>
    ),
  },
  {
    title: 'Version pinning',
    body: (
      <>
        Each editor integration declares a compatible <Code size="inherit">ironls</Code> version range. If your binary falls outside
        the range, the integration refuses to start it and says so, so your project never silently runs
        against an incompatible server. Update the editor integration together with Iron.
      </>
    ),
  },
  {
    title: 'Logs',
    body: (
      <>
        Start <Code size="inherit">ironls</Code> with <Code size="inherit">--log-level=debug</Code> for verbose output; in VS Code
        that is the setting <Code size="inherit">iron.languageServer.logLevel</Code>. Each editor exposes the server’s
        stderr stream through its standard logs panel. Use it when diagnosing startup or version-mismatch issues.
      </>
    ),
  },
];

export default function Lsp() {
  return (
    <SiteShell current="/lsp/">
      <Section variant="transparent" padding={8} paddingBlock={10}>
        <VStack gap={3} maxWidth={920} style={{marginInline: 'auto'}}>
          <Heading level={1} type="display-2">
            Iron LSP
          </Heading>
          <Text type="large" color="secondary" textWrap="pretty">
            Real-time language intelligence for <Code size="inherit">.iron</Code> files in VS Code, Neovim, and Zed.
            Diagnostics that match the compiler exactly, never a divergence between what your editor flags and what{' '}
            <Code size="inherit">ironc</Code> produces.
          </Text>
        </VStack>
      </Section>

      <PageSection variant="muted" title="What you get" maxWidth={920}>
        <Ledger rows={FEATURES} />
      </PageSection>

      <PageSection
        title="Editor extensions"
        maxWidth={920}
        subtitle={
          <>
            The Iron installer ships <Code size="inherit">iron</Code> and <Code size="inherit">ironc</Code>{' '}
            only. The language server, <Code size="inherit">ironls</Code>, is published with each release as an{' '}
            <Code size="inherit">{'ironls-v<version>-<platform>'}</Code> archive with its SHA-256 beside it, for Linux
            x86_64, macOS (Apple silicon and Intel) and Windows x86_64. The VS Code extension file carries its own
            copy, the Zed extension can download one, and Neovim runs the one on your PATH (see Configuration
            below).
          </>
        }>
        <Ledger rows={EDITORS} />
      </PageSection>

      <PageSection variant="muted" title="Configuration" maxWidth={920}>
        <Ledger rows={CONFIGURATION} />
      </PageSection>
    </SiteShell>
  );
}
