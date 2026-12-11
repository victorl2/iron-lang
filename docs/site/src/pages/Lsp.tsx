import {Button} from '@astryxdesign/core/Button';
import {Code} from '@astryxdesign/core/Code';
import {List, ListItem} from '@astryxdesign/core/List';
import {Section} from '@astryxdesign/core/Section';
import {VStack} from '@astryxdesign/core/Stack';
import {Heading, Text} from '@astryxdesign/core/Text';
import {Ledger, type LedgerRow} from '../components/Ledger';
import {PageSection} from '../components/PageSection';
import {SiteShell} from '../components/SiteShell';
import {GITHUB_REPO, type PageMeta} from '../site';

export const meta: PageMeta = {
  title: 'Iron LSP: editor support',
  description:
    "Iron's official Language Server Protocol implementation. Diagnostics, hover, goto-definition, completion, and rename for VSCode, Neovim, and Zed.",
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
        Walk supertypes and subtypes for any object. Quick fixes for common diagnostics. Format on save via{' '}
        <Code size="inherit">ironc fmt</Code>.
      </>
    ),
  },
];

const EDITORS: LedgerRow[] = [
  {
    title: 'VSCode',
    body: (
      <>
        Search “Iron LSP” in the Marketplace (coming soon). Until the publish lands, package the extension from{' '}
        <Code size="inherit">editors/vscode</Code> (<Code size="inherit">npm run package</Code>) and install the resulting <Code size="inherit">.vsix</Code>.
      </>
    ),
    link: ['VSCode extension', `${GITHUB_REPO}/tree/main/editors/vscode`],
  },
  {
    title: 'Neovim',
    body: 'Built-in LSP client + the Iron filetype plugin. Drop the snippet from the Neovim README into your config.',
    link: ['Neovim setup', `${GITHUB_REPO}/tree/main/editors/neovim`],
  },
  {
    title: 'Zed',
    body: (
      <>
        Search “Iron LSP” in the Zed extensions panel. The extension downloads <Code size="inherit">ironls</Code> from the matching
        release and verifies its SHA-256.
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
          If you’ve built <Code size="inherit">ironls</Code> locally and want your editor to use it instead of the downloaded
          release binary, set the path override:
        </Text>
        <List listStyle="disc" density="compact">
          <ListItem
            label={
              <Text type="supporting" color="secondary">
                <Text weight="semibold">VSCode</Text>: <Code size="inherit">"iron.languageServer.path"</Code> in{' '}
                <Code size="inherit">settings.json</Code>
              </Text>
            }
          />
          <ListItem
            label={
              <Text type="supporting" color="secondary">
                <Text weight="semibold">Neovim</Text>: pass <Code size="inherit">{'cmd = { "/path/to/ironls" }'}</Code> when
                calling <Code size="inherit">vim.lsp.start</Code>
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
        Each editor extension declares a compatible <Code size="inherit">ironls</Code> version range. If your binary falls outside
        the range, the extension refuses to spawn it and shows a notification, so your project never silently runs
        against an incompatible server.
      </>
    ),
  },
  {
    title: 'Logs',
    body: (
      <>
        Set <Code size="inherit">iron_lsp_log_level</Code> to <Code size="inherit">debug</Code> for verbose output. Each editor exposes the LSP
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
            Real-time language intelligence for <Code size="inherit">.iron</Code> files in VSCode, Neovim, and Zed.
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
            The Iron installer tarball ships <Code size="inherit">iron</Code> and <Code size="inherit">ironc</Code>{' '}
            only. <Code size="inherit">ironls</Code> is distributed separately as an{' '}
            <Code size="inherit">{'ironls-v<version>'}</Code> tarball on each release. The Zed extension downloads
            and verifies it automatically; VSCode and Neovim users point their config at a built or downloaded{' '}
            <Code size="inherit">ironls</Code> binary (see Configuration below).
          </>
        }>
        <Ledger rows={EDITORS} />
      </PageSection>

      <PageSection variant="muted" title="Configuration" maxWidth={920}>
        <Ledger rows={CONFIGURATION} />
      </PageSection>

      <PageSection
        title="The parity guarantee"
        maxWidth={920}
        subtitle={
          <>
            Iron’s LSP isn’t a parallel implementation of the language: it links the compiler frontend (
            <Code size="inherit">iron_compiler</Code>) directly as a static library. Every diagnostic span, every
            error code, every type lookup comes from the same code path that <Code size="inherit">ironc</Code> uses.
            That is the core promise: what your editor flags, the compiler flags. CI runs a byte-identical comparison
            on every commit to ensure they never drift.
          </>
        }>
        <VStack hAlign="start">
          <Button label="Read the LSP source" variant="secondary" href={`${GITHUB_REPO}/blob/main/src/lsp/`} />
        </VStack>
      </PageSection>
    </SiteShell>
  );
}
