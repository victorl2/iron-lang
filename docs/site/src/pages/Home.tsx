import {useState, type ReactNode} from 'react';
import {VStack} from '@astryxdesign/core/Stack';
import {Tab, TabList} from '@astryxdesign/core/TabList';
import nativeCollections from '@repo/docs/examples/native_collections.iron?raw';
import nativeComptime from '@repo/docs/examples/native_comptime.iron?raw';
import nativeFailure from '@repo/docs/examples/native_failure.iron?raw';
import nativeConcurrency from '@repo/docs/examples/native_concurrency.iron?raw';
import nativeMemory from '@repo/docs/examples/native_memory.iron?raw';
import httpService from '../../content/samples/http_service.iron?raw';
import {ExampleTrace, traceLines, type ExampleId} from '../components/ExampleTrace';
import {CodeSample} from '../components/CodeSample';
import {StampingPress} from '../components/StampingPress';
import {Benchmarks} from '../components/Benchmarks';
import {LandingHero} from '../components/LandingHero';
import {HeroProgram} from '../components/HeroProgram';
import {SubsetExplorer} from '../components/SubsetExplorer';
import {GITHUB_REPO, type PageMeta} from '../site';

export const meta: PageMeta = {
  title: 'Iron — A language for humans and machines alike',
  description:
    'Iron is a general-purpose native programming language for tools, services, data processing, simulations, and games. Explicit and safe memory control, first-class concurrency, and readable code.',
  path: '/',
};

type Feature = {
  id: ExampleId;
  tab: string;
  body: ReactNode;
  file: string;
  code: string;
  example?: string;
  output?: string;
};

const FEATURES: Feature[] = [
  {
    id: 'memory',
    tab: 'Memory',
    body: (
      <>
        Three buffers, three lifetimes. Step through <code>main</code> to see when the stack, heap and shared buffers
        are released.{' '}
        <a className="reading" href="/borrow-checking/">
          Borrow checking ↗
        </a>
      </>
    ),
    file: 'memory.iron',
    code: nativeMemory,
    example: 'native_memory',
    output: 'stack, heap, shared\ndrop heap\ndrop shared\ndrop stack',
  },
  {
    id: 'concurrency',
    tab: 'Concurrency',
    body: (
      <>
        Count multiples of seven in parallel while another task adds up the numbers from 0 to 99. A mutex protects the
        count.{' '}
        <a className="reading" href="/docs/#7-concurrency">
          Tasks and channels ↗
        </a>
      </>
    ),
    file: 'concurrency.iron',
    code: nativeConcurrency,
    example: 'native_concurrency',
    output: 'total=4950 multiples of 7=143',
  },
  {
    id: 'comptime',
    tab: 'Compile time',
    body: (
      <>Build a Fibonacci table before the program runs. The same function works at compile time and at run time.</>
    ),
    file: 'comptime.iron',
    code: nativeComptime,
    example: 'native_comptime',
    output: 'compile time: fib(40)=102334155\nrun time: fib(10)=55',
  },
  {
    id: 'collections',
    tab: 'Maps and sets',
    body: <>Count words in a map, then use a set to find the distinct numbers in a list.</>,
    file: 'collections.iron',
    code: nativeCollections,
    example: 'native_collections',
    output: 'iron=3\nmap=1\nset=1\ndistinct=3 has2=true has9=false',
  },
  {
    id: 'failure',
    tab: 'Failure',
    body: (
      <>
        Try a valid order, an oversized order or a typo. The caller handles each outcome with <code>match</code>.{' '}
        <a className="reading" href="/handling-failure/">
          Handling failures ↗
        </a>
      </>
    ),
    file: 'failure.iron',
    code: nativeFailure,
    example: 'native_failure',
    output: '250 lots\n2500 is over the limit\n25o is not a number',
  },
  {
    id: 'networking',
    tab: 'Networking',
    body: (
      <>
        Choose a path to see how a small HTTP service responds.{' '}
        <a className="reading" href="/networking/">
          Networking ↗
        </a>
      </>
    ),
    file: 'service.iron',
    code: httpService,
  },
];

const panels = FEATURES.map((feature) => ({...feature, highlights: traceLines(feature.id, feature.code)}));

function FeaturePanel({feature, active = true}: {feature: (typeof panels)[number]; active?: boolean}) {
  const [step, setStep] = useState(0);
  return (
    <VStack gap={5} id={`feature-${feature.id}`} className="sample">
      <p className="intro">{feature.body}</p>
      <ExampleTrace id={feature.id} active={active} step={step} setStep={setStep} />
      <div className="listing">
        <CodeSample
          compact
          code={feature.code}
          highlightLines={active ? feature.highlights[step] : undefined}
          title={feature.file}
          example={feature.example}
        />
        {feature.output && (
          <details>
            <summary>Program output</summary>
            <pre>{feature.output}</pre>
          </details>
        )}
      </div>
    </VStack>
  );
}

const [memory, concurrency, ...more] = panels;
function MoreExamples() {
  const [active, setActive] = useState<string>(more[0].id);
  return (
    <VStack gap={6}>
      <TabList
        role="tablist"
        aria-label="More Iron examples"
        value={active}
        onChange={setActive}
        hasDivider
        edge="outsetStart">
        {more.map((feature) => (
          <Tab panelId={`example-${feature.id}`} key={feature.id} value={feature.id} label={feature.tab} />
        ))}
      </TabList>
      {more.map((feature) => (
        <div
          key={feature.id}
          role="tabpanel"
          aria-label={feature.tab}
          id={`example-${feature.id}`}
          hidden={feature.id !== active}>
          <FeaturePanel feature={feature} active={active === feature.id} />
        </div>
      ))}
    </VStack>
  );
}

export default function Home() {
  return (
    <VStack className="landing" gap={0}>
      <LandingHero />
      <main className="wrap">
        <Benchmarks />
        <div id="examples" tabIndex={-1}>
          <section className="chapter" id="loops">
            <h2>loops</h2>
            <StampingPress />
          </section>
          <section className="chapter" id="memory">
            <h2>explicit memory</h2>
            <FeaturePanel feature={memory} />
          </section>
          <section className="chapter" id="concurrency">
            <h2>parallel loops</h2>
            <FeaturePanel feature={concurrency} />
          </section>
          <section className="chapter" id="more">
            <h2 id="use-cases">more examples</h2>
            <MoreExamples />
          </section>
          <section className="chapter" id="compiler">
            <h2>native code</h2>
            <section className="compiler">
              <SubsetExplorer />
              <HeroProgram />
            </section>
          </section>
        </div>
      </main>
      <footer className="wrap signoff">
        <nav className="end-links" aria-label="Next steps">
          <a href="#top">↑ Install Iron</a>
          <a href="/guide/">First project ↗</a>
          <a href="/install/">Install guide ↗</a>
          <a href="/llms/iron.md">Agent guide ↗</a>
        </nav>
        <p>
          Iron is open source under the <a href={GITHUB_REPO + '/blob/main/LICENSE'}>Apache 2.0 license</a>.
        </p>
        <p>
          Created by <a href="https://victorfts.com/">Victor Ferreira T da Silva</a>.{' '}
          <a href="/iron-on-dark.svg">Logo ↗</a>
        </p>
      </footer>
    </VStack>
  );
}
