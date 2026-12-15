import {useEffect, useState} from 'react';
import {Card} from '@astryxdesign/core/Card';
import {Code} from '@astryxdesign/core/Code';
import {Link} from '@astryxdesign/core/Link';
import {Section} from '@astryxdesign/core/Section';
import {VStack} from '@astryxdesign/core/Stack';
import {Tab, TabList} from '@astryxdesign/core/TabList';
import {Heading, Text} from '@astryxdesign/core/Text';
import {CodeSample} from '../components/CodeSample';
import {Ledger, type LedgerRow} from '../components/Ledger';
import {PageSection} from '../components/PageSection';
import {SiteShell} from '../components/SiteShell';
import {GITHUB_REPO, type PageMeta} from '../site';

export const meta: PageMeta = {
  title: 'Install Iron',
  description: 'Install the Iron programming language on macOS, Linux or Windows with a single command.',
  path: '/install/',
};

type Platform = 'unix' | 'windows';

const UNIX_COMMAND = "curl --proto '=https' --tlsv1.2 -sSfL https://ironlang.dev/install.sh | sh";
const WINDOWS_COMMAND = 'irm https://ironlang.dev/install.ps1 | iex';

/** The visitor's platform once the page runs; null in the static copy and when it cannot be told. */
function useDetectedPlatform(): {platform: Platform; name: string} | null {
  const [detected, setDetected] = useState<{platform: Platform; name: string} | null>(null);
  useEffect(() => {
    const agent = navigator.userAgent || '';
    if (/Win/.test(navigator.platform || '') || /Windows/.test(agent)) {
      setDetected({platform: 'windows', name: 'Windows'});
    } else if (/Mac/.test(navigator.platform || '') || /Macintosh/.test(agent)) {
      setDetected({platform: 'unix', name: 'macOS'});
    } else if (/Linux/.test(agent)) {
      setDetected({platform: 'unix', name: 'Linux'});
    }
  }, []);
  return detected;
}

const STEPS: LedgerRow[] = [
  {
    title: 'Downloads the latest release',
    body: 'Fetches the archive for your OS and architecture from GitHub releases and checks its SHA-256.',
  },
  {
    title: 'Installs the compiler',
    body: (
      <>
        Places <Code size="inherit">iron</Code> and <Code size="inherit">ironc</Code> in <Code size="inherit">~/.iron/bin</Code> and
        the runtime and standard library in <Code size="inherit">~/.iron/lib</Code>. On macOS and Linux it creates an env
        file at <Code size="inherit">~/.iron/env</Code>.
      </>
    ),
  },
  {
    title: 'Configures your PATH',
    body: (
      <>
        On macOS and Linux, updates your shell profile (<Code size="inherit">.bashrc</Code>, <Code size="inherit">.zshrc</Code> or{' '}
        <Code size="inherit">.bash_profile</Code>; <Code size="inherit">.profile</Code> when none of them exists) to source{' '}
        <Code size="inherit">~/.iron/env</Code> on startup. On Windows, adds <Code size="inherit">%USERPROFILE%\.iron\bin</Code> to
        the user PATH.
      </>
    ),
  },
  {
    title: 'Installs the web SDK (macOS and Linux)',
    body: (
      <>
        Clones and installs the Emscripten SDK into <Code size="inherit">~/.iron/emsdk</Code> for{' '}
        <Code size="inherit">iron build --target=web</Code>, when <Code size="inherit">git</Code> is available. This is the
        largest part of the installation.
      </>
    ),
  },
];

const AFTERWARDS: LedgerRow[] = [
  {
    title: 'The C toolchain comes with the first build',
    body: (
      <>
        Iron compiles through C with its own pinned LLVM. The first build downloads it to{' '}
        <Code size="inherit">~/.iron/toolchain</Code> and checks its SHA-256;{' '}
        <Code size="inherit">iron toolchain install</Code> does it ahead of time and{' '}
        <Code size="inherit">iron --version</Code> shows whether it is there.
      </>
    ),
  },
  {
    title: 'What the system provides',
    body: (
      <>
        On Linux (x86_64, glibc 2.28 or newer), the C library development package (
        <Code size="inherit">libc6-dev</Code> or <Code size="inherit">glibc-devel</Code>). On macOS, the Xcode command line
        tools. On Windows, nothing more: the archive carries the runtime, so neither Visual Studio nor its Build
        Tools is needed. <Code size="inherit">iron toolchain check</Code> tells what is missing.
      </>
    ),
  },
  {
    title: 'A specific version, or the development build',
    body: (
      <>
        Add <Code size="inherit">{'| sh -s -- --version <tag>'}</Code> in place of <Code size="inherit">| sh</Code> for one
        release, or <Code size="inherit">--dev</Code> for the rolling build of main (needs Python 3). On Windows,
        download <Code size="inherit">install.ps1</Code> and run it with <Code size="inherit">{'-Version <tag>'}</Code> or{' '}
        <Code size="inherit">-Dev</Code>.
      </>
    ),
  },
];

const METHODS: LedgerRow[] = [
  {
    title: 'Download a release',
    body: 'Pre-built binaries for macOS (arm64, x86_64), Linux (x86_64) and Windows (x86_64) are available on the releases page.',
    link: ['View releases', `${GITHUB_REPO}/releases`],
  },
  {
    title: 'Build from source',
    body: 'Build the compiler yourself. Requires CMake, Ninja and the pinned toolchain, which a script of the repository downloads.',
    link: ['Build instructions', `${GITHUB_REPO}/blob/main/INSTALL.md`],
  },
  {
    title: 'Explore examples',
    body: 'Start with a small native program, then explore tools, network services, simulations, graphics, and games.',
    link: ['Try a native example', '/docs/#51-the-entry-point'],
  },
];

export default function Install() {
  const detected = useDetectedPlatform();
  const [chosen, setChosen] = useState<Platform | null>(null);
  const platform = chosen ?? detected?.platform ?? 'unix';

  return (
    <SiteShell current="/install/">
      <Section variant="transparent" padding={8} paddingBlock={10}>
        <VStack gap={8} maxWidth={920} style={{marginInline: 'auto'}}>
          <VStack gap={3}>
            <Heading level={1} type="display-2">
              Install Iron
            </Heading>
            <Text type="large" color="secondary" textWrap="pretty">
              Get up and running with a single command. Pre-built binaries are available for macOS, Linux and
              Windows.
            </Text>
          </VStack>

          <Card>
            <VStack gap={4}>
              <TabList
                value={platform}
                onChange={value => setChosen(value as Platform)}
                hasDivider
                edge="outset">
                <Tab value="unix" label="macOS / Linux" panelId="install-unix" />
                <Tab value="windows" label="Windows" panelId="install-windows" />
              </TabList>
              {platform === 'unix' ? (
                <VStack gap={4} id="install-unix" role="tabpanel">
                  <Text>
                    {detected?.platform === 'unix' ? (
                      <>
                        It looks like you’re running <Text weight="semibold">{detected.name}</Text>. Run the
                        following in your terminal to install Iron:
                      </>
                    ) : (
                      'On macOS or Linux, run the following in your terminal to install Iron:'
                    )}
                  </Text>
                  <CodeSample code={UNIX_COMMAND} language="bash" title="Terminal" />
                  <Text type="supporting" color="secondary">
                    This downloads and runs{' '}
                    <Link href={`${GITHUB_REPO}/blob/main/scripts/install.sh`} type="supporting">
                      install.sh
                    </Link>
                    , which installs <Code size="inherit">iron</Code> and <Code size="inherit">ironc</Code> to{' '}
                    <Code size="inherit">~/.iron/bin</Code> and configures your shell PATH. You may need to restart your
                    terminal or run <Code size="inherit">source "$HOME/.iron/env"</Code> to get started; then{' '}
                    <Code size="inherit">iron --version</Code> shows what is installed.
                  </Text>
                </VStack>
              ) : (
                <VStack gap={4} id="install-windows" role="tabpanel">
                  <Text>
                    {detected?.platform === 'windows' ? (
                      <>
                        It looks like you’re running <Text weight="semibold">Windows</Text>. Run the following in
                        PowerShell to install Iron:
                      </>
                    ) : (
                      'On Windows, run the following in PowerShell to install Iron:'
                    )}
                  </Text>
                  <CodeSample code={WINDOWS_COMMAND} language="powershell" title="PowerShell" />
                  <Text type="supporting" color="secondary">
                    This downloads and runs{' '}
                    <Link href={`${GITHUB_REPO}/blob/main/scripts/install.ps1`} type="supporting">
                      install.ps1
                    </Link>
                    , which installs <Code size="inherit">iron.exe</Code> and <Code size="inherit">ironc.exe</Code> to{' '}
                    <Code size="inherit">%USERPROFILE%\.iron\bin</Code> and adds it to your PATH. Programs link against the
                    runtime that ships in the archive, so neither Visual Studio nor its Build Tools is needed; the C
                    compiler is Iron’s own pinned toolchain, downloaded on first use.
                  </Text>
                </VStack>
              )}
            </VStack>
          </Card>
        </VStack>
      </Section>

      <PageSection variant="muted" title="What the installer does" maxWidth={920}>
        <Ledger rows={STEPS} isNumbered />
      </PageSection>

      <PageSection title="After installing" maxWidth={920}>
        <Ledger rows={AFTERWARDS} />
      </PageSection>

      <PageSection variant="muted" title="Other installation methods" maxWidth={920}>
        <Ledger rows={METHODS} />
      </PageSection>
    </SiteShell>
  );
}
