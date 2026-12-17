import {useState, useSyncExternalStore, type ReactNode} from 'react';
import {Button} from '@astryxdesign/core/Button';
import {Code} from '@astryxdesign/core/Code';
import {Divider} from '@astryxdesign/core/Divider';
import {Grid} from '@astryxdesign/core/Grid';
import {List, ListItem} from '@astryxdesign/core/List';
import {Section} from '@astryxdesign/core/Section';
import {HStack, VStack} from '@astryxdesign/core/Stack';
import {Tab, TabList} from '@astryxdesign/core/TabList';
import {Heading, Text} from '@astryxdesign/core/Text';
import {Link} from '@astryxdesign/core/Link';
import nativeCollections from '@repo/docs/examples/native_collections.iron?raw';
import nativeComptime from '@repo/docs/examples/native_comptime.iron?raw';
import nativeFailure from '@repo/docs/examples/native_failure.iron?raw';
import nativeConcurrency from '@repo/docs/examples/native_concurrency.iron?raw';
import nativeMemory from '@repo/docs/examples/native_memory.iron?raw';
import httpService from '../../content/samples/http_service.iron?raw';
import {CodeSample} from '../components/CodeSample';
import {HeroProgram} from '../components/HeroProgram';
import {Ledger} from '../components/Ledger';
import {PageSection} from '../components/PageSection';
import {SiteShell} from '../components/SiteShell';
import {GITHUB_REPO, type PageMeta} from '../site';

export const meta: PageMeta = {
  title: 'Iron: native performance, explicit control, readable code',
  description:
    'Iron is a general-purpose native programming language for tools, services, data processing, simulations, and games. Explicit memory control, first-class concurrency, and readable code.',
  path: '/',
};

const PILLARS = [
  {
    title: 'Native compilation',
    body: 'Iron compiles through C to native binaries with the Iron runtime linked in. There is no Iron VM and no tracing garbage collector.',
  },
  {
    title: 'Control',
    body: 'You manage memory explicitly: stack, heap or reference counting, with compiler-assisted safety nets.',
  },
  {
    title: 'Concurrency',
    body: 'Spawned tasks, parallel loops, channels and mutexes are language features, not library afterthoughts.',
  },
  {
    title: 'Legible',
    body: 'No operator overloading, no implicit conversions, no hidden control flow. Iron code does what it reads as.',
  },
];

const USE_CASES = [
  {
    title: 'Tools and data',
    body: 'Command-line utilities and data-processing programs with explicit resource lifetimes.',
    link: ['Try a native example', '/docs/#51-the-entry-point'],
  },
  {
    title: 'Network services',
    body: 'HTTP and HTTPS, WebSocket, TCP, UDP and file I/O with explicit deadlines and cleanup.',
    link: ['Build a client or service', '/networking/'],
  },
  {
    title: 'Simulations and compute',
    body: 'Numerical work and concurrent tasks with typed values and native code.',
    link: ['Explore concurrency', '/docs/#7-concurrency'],
  },
  {
    title: 'Graphics and games',
    body: "Raylib for visualization, interactive applications and games, one part of Iron’s broader toolkit.",
    link: ['Explore Raylib', '/raylib/'],
  },
] as const;

type Feature = {
  id: string;
  tab: string;
  title: string;
  body: ReactNode;
  points: ReactNode[];
  file: string;
  code: string;
  example?: string;
  /** What the program prints, as CI checks it on every commit. */
  output?: string;
};

const FEATURES: Feature[] = [
  {
    id: 'memory',
    tab: 'Memory',
    title: 'Memory, your way',
    body: 'Every value gets its lifetime where it is created: the stack by default, the heap or shared ownership when you ask.',
    points: [
      <>
        <Code>heap</Code> values end with <Code>free</Code>, usually as <Code>defer free</Code>
      </>,
      <>
        <Code>shared</Code> counts its owners, and <Code>weak</Code> looks without keeping alive
      </>,
      <>
        <Code>drop</Code> runs when a value reaches the end of its life
      </>,
    ],
    file: 'memory.iron',
    code: nativeMemory,
    example: 'native_memory',
    output: 'stack, heap, shared\ndrop heap\ndrop shared\ndrop stack',
  },
  {
    id: 'concurrency',
    tab: 'Concurrency',
    title: 'First-class concurrency',
    body: 'Tasks, parallel loops, locks and channels are part of the language.',
    points: [
      <>
        <Code>spawn</Code> starts a task and <Code>await</Code> takes its result
      </>,
      <>
        <Code>for ... parallel</Code> runs the iterations on several threads
      </>,
      <>
        A parallel body cannot write outer bindings, so shared state goes through a <Code>Mutex</Code>
      </>,
    ],
    file: 'concurrency.iron',
    code: nativeConcurrency,
    example: 'native_concurrency',
    output: 'total=4950 multiples of 7=143',
  },
  {
    id: 'comptime',
    tab: 'Compile time',
    title: 'Compile-time evaluation',
    body: (
      <>
        <Code>comptime</Code> runs ordinary Iron code in the compiler and keeps the result as a constant.
      </>
    ),
    points: [
      'Build lookup tables while compiling',
      'The same function works at run time and at compile time',
      <>
        Embed a file in the binary with <Code>read_file</Code>
      </>,
    ],
    file: 'comptime.iron',
    code: nativeComptime,
    example: 'native_comptime',
    output: 'compile time: fib(40)=102334155\nrun time: fib(10)=55',
  },
  {
    id: 'collections',
    tab: 'Maps and sets',
    title: 'Maps and sets',
    body: (
      <>
        <Code>Map[K, V]</Code> and <Code>Set[T]</Code> are part of the standard surface, with the ownership rules of
        lists.
      </>
    ),
    points: [
      <>
        <Code>get</Code> on a missing key is a panic, never a silent default
      </>,
      <>
        <Code>for (key, value) in m</Code> and <Code>for item in s</Code>
      </>,
      <>
        No implicit copies: <Code>copy()</Code>, <Code>take()</Code> or share as <Code>shared</Code>
      </>,
    ],
    file: 'collections.iron',
    code: nativeCollections,
    example: 'native_collections',
    output: 'iron=3\nmap=1\nset=1\ndistinct=3 has2=true has9=false',
  },
  {
    id: 'failure',
    tab: 'Failure',
    title: 'Failure is a value',
    body: (
      <>
        No exceptions: a function that can fail returns a <Code>Result</Code>, and the caller cannot read the value
        without having looked at the failure. <Link href="/handling-failure/">Handling failure</Link> is the guide.
      </>
    ),
    points: [
      <>
        <Code>T?</Code> for a value that may be absent, <Code>Result[T, E]</Code> for an operation that can fail, a
        panic for a broken invariant
      </>,
      <>
        <Code>match</Code> must cover <Code>Ok</Code> and <Code>Err</Code>, and the error is an enum that keeps the
        cause
      </>,
      <>
        A fallback is asked for by name: <Code>value_or</Code>, <Code>to_int_or</Code>
      </>,
    ],
    file: 'failure.iron',
    code: nativeFailure,
    example: 'native_failure',
    output: '250 lots\n2500 is over the limit\n25o is not a number',
  },
  {
    id: 'networking',
    tab: 'Networking',
    title: 'Networking, batteries included',
    body: 'HTTP and HTTPS, WebSocket, TCP, UDP, DNS and RFC 3986 URLs in the standard library. Errors are values, never exceptions.',
    points: [
      'Timeouts are deadlines the runtime honours, from DNS through TLS',
      'Verified HTTPS and WSS clients plus TLS-backed servers',
      'One task for each connection, started with spawn',
    ],
    file: 'service.iron',
    code: httpService,
  },
];

function FeaturePanel({feature}: {feature: Feature}) {
  return (
    <Grid columns={{minWidth: 320, max: 2}} gap={8} id={`feature-${feature.id}`}>
      <VStack gap={4}>
        <Heading level={3}>{feature.title}</Heading>
        <Text color="secondary">{feature.body}</Text>
        <List listStyle="disc" density="compact">
          {feature.points.map((point, index) => (
            <ListItem key={index} label={point} />
          ))}
        </List>
      </VStack>
      <VStack gap={2}>
        <CodeSample code={feature.code} title={feature.file} example={feature.example} />
        {feature.output && <CodeSample code={feature.output} title="Output" language="plaintext" />}
      </VStack>
    </Grid>
  );
}

const HIDDEN = {display: 'none'} as const;

/** Whether the page runs script never changes, so nothing is subscribed. */
const subscribeToNothing = () => () => {};

/** The features: tabs once the page runs, and all of them in order in the static copy. */
function Features() {
  const [active, setActive] = useState(FEATURES[0].id);
  const isInteractive = useSyncExternalStore(
    subscribeToNothing,
    () => true,
    () => false,
  );
  if (!isInteractive) {
    return (
      <VStack gap={10}>
        {FEATURES.map(feature => (
          <FeaturePanel key={feature.id} feature={feature} />
        ))}
      </VStack>
    );
  }
  return (
    <VStack gap={6}>
      <TabList value={active} onChange={setActive} hasDivider edge="outsetStart">
        {FEATURES.map(feature => (
          <Tab key={feature.id} value={feature.id} label={feature.tab} />
        ))}
      </TabList>
      {/* Every panel stays in the page, so each example is in the document; only the chosen one shows. */}
      {FEATURES.map(feature => (
        <VStack key={feature.id} style={feature.id === active ? undefined : HIDDEN}>
          <FeaturePanel feature={feature} />
        </VStack>
      ))}
    </VStack>
  );
}

export default function Home() {
  return (
    <SiteShell footer="full">
      <Section variant="transparent" padding={8} paddingBlock={10}>
        <Grid columns={{minWidth: 340, max: 2}} gap={8} align="center" maxWidth={1120} style={{marginInline: 'auto'}}>
          <VStack gap={6}>
            <Heading level={1} type="display-1" textWrap="balance">
              Native performance. Explicit control. Readable code.
            </Heading>
            <Text type="large" color="secondary" textWrap="pretty">
              A general-purpose language that compiles through C to native binaries.
            </Text>
            <HStack gap={3} wrap="wrap">
              <Button label="Get started" variant="primary" size="lg" href="/docs/" />
              <Button label="See examples" variant="secondary" size="lg" href="/docs/#51-the-entry-point" />
            </HStack>
            <HStack gap={3} wrap="wrap" vAlign="center">
              <Text type="code" color="secondary">
                {__IRON_VERSION__}
              </Text>
              <Divider orientation="vertical" />
              <Text type="supporting" color="secondary">
                Alpha, expect breaking changes
              </Text>
              <Divider orientation="vertical" />
              <Text type="supporting" color="secondary">
                Apache 2.0
              </Text>
            </HStack>
          </VStack>
          <HeroProgram />
        </Grid>
      </Section>

      <PageSection variant="muted" title="Build software with control and clarity">
        <Ledger rows={PILLARS} />
      </PageSection>

      <PageSection title="Power where you need it">
        <Features />
      </PageSection>

      <PageSection id="use-cases" variant="muted" title="One language, many kinds of software">
        <Ledger rows={USE_CASES.map(useCase => ({...useCase}))} />
      </PageSection>

      <PageSection
        id="install"
        title="Install with one command"
        subtitle="Pre-built binaries for macOS, Linux and Windows.">
        <VStack gap={6}>
          <CodeSample
            code="curl --proto '=https' --tlsv1.2 -sSfL https://ironlang.dev/install.sh | sh"
            language="bash"
            title="Terminal"
          />
          <HStack gap={3} wrap="wrap">
            <Button label="Install Iron" variant="primary" size="lg" href="/install/" />
            <Button
              label="Build from source"
              variant="secondary"
              size="lg"
              href={`${GITHUB_REPO}/blob/main/INSTALL.md`}
            />
          </HStack>
        </VStack>
      </PageSection>
    </SiteShell>
  );
}
