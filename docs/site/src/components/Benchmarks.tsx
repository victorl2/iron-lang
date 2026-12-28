import {useState} from 'react';
import sampleFile from '../../content/benchmarks/samples.csv?url';
import {GITHUB_REPO} from '../site';

// These versions describe a single recorded run, independent of the current installer.
const medians = __IRON_MEDIANS__;
const version = '9.0.0-alpha';
const implementations: Record<string, [string, string]> = {
  iron: ['Iron', version],
  simdjson_dom: ['simdjson DOM', '5.6.0'],
  simdjson_od: ['simdjson On-Demand', '5.6.0'],
  yyjson: ['yyjson', '0.13.0'],
  rapidjson: ['RapidJSON', '297637b'],
  jq: ['jq', '1.8.2'],
  memchr: ['memchr', '2.8.4'],
  ripgrep: ['ripgrep', '16.0.0'],
};

const tasks = {
  serialize: ['Write JSON', 'wrote JSON'],
  parse: ['Parse JSON', 'parsed JSON'],
  traverse: ['Walk JSON', 'traversed JSON'],
  filter: ['Filter JSON', 'filtered 35,000 accounts'],
  count: ['Search logs', 'searched 500,000 lines'],
};
type Task = keyof typeof tasks;
const jsonFiles = medians.filter((row) => row.task === 'parse' && row.implementation === 'iron');

function Method({task}: {task: Task}) {
  const cli = task === 'filter' || task === 'count';
  return (
    <details className="method">
      <summary>Method and data</summary>
      <p>
        Apple M5, macOS 26.5.1, December 28, 2026 UTC. Iron used the release build.{' '}
        {task === 'count'
          ? 'The Rust program used rustc 1.99.0 with Cargo’s release profile.'
          : 'C and C++ used clang 23.1.2 with -O3.'}{' '}
        Bars show the original input size divided by median time.
      </p>
      {cli ? (
        <p>
          {task === 'filter'
            ? 'The filter prints the email of each active account with a score of at least 0.9. Iron parses the full JSON tree. The C++ program uses simdjson On-Demand to skip unused fields. jq runs a query supplied on the command line.'
            : 'Iron counts the literal “status=503” in a string. The Rust program uses memchr on bytes. ripgrep uses fixed-string matching. The search term includes a trailing space. All three found 5,155 matches.'}{' '}
          Each program had six warmups and 30 measured runs in rotating order. Timing includes startup, reading a cached
          file and writing output. Every result matched the expected bytes.
        </p>
      ) : (
        <p>
          Each library starts with the input in memory. The order rotates between rounds, with five warmups per process
          and 100 timed operations per library in total.{' '}
          {task === 'serialize'
            ? 'Each writer converts a pre-parsed tree to compact JSON. The timer excludes parsing.'
            : task === 'traverse'
              ? 'Timing includes parsing. On-Demand reads values lazily. All five implementations visit every value and produce the same checksum.'
              : 'Each parser builds its own tree. simdjson reuses its parser and receives pre-padded input.'}
        </p>
      )}
      <p>
        <a href={GITHUB_REPO + '/tree/main/bench/site'}>Reproduce the run</a>
        {' · '}
        <a href={sampleFile} download="iron-samples.csv">
          Raw samples (CSV)
        </a>
      </p>
    </details>
  );
}

export function Benchmarks() {
  const [task, setTask] = useState<Task>('serialize');
  const [fixture, setFixture] = useState('gsoc-2018.json');
  const [reference, setReference] = useState('');
  const cli = task === 'filter' || task === 'count';
  const samples = medians.filter((row) => row.task === task && (cli || row.fixture === fixture));
  const others = samples.filter((row) => row.implementation !== 'iron');
  const baseline = others.find((row) => row.implementation === reference) ?? others[0];
  // All programs receive the same input. Speed is inversely proportional to time.
  const relative = baseline.ns / samples.find((row) => row.implementation === 'iron')!.ns;
  const bars = samples.map(({implementation, ns, bytes}) => ({
    implementation,
    value: bytes / ns,
    time: cli ? (ns / 1e6).toFixed(2) + ' ms' : (ns / 1e3).toFixed(1) + ' μs',
  }));
  const max = Math.max(...bars.map((bar) => bar.value));
  return (
    <section id="benchmarks" className="chapter" tabIndex={-1} aria-labelledby="benchmark-title">
      <h2 id="benchmark-title">benchmarks</h2>
      <div className="workloads" role="group" aria-label="Benchmark workload">
        {(Object.keys(tasks) as Task[]).map((key) => (
          <button key={key} type="button" aria-pressed={task === key} onClick={() => setTask(key)}>
            {tasks[key][0]}
          </button>
        ))}
      </div>
      <div className="scenario">
        <p>
          Iron {tasks[task][1]} at <output>{relative.toFixed(2)}×</output> the speed of{' '}
          <noscript>{implementations[baseline.implementation][0]}</noscript>
          <select
            aria-label="Reference implementation"
            value={baseline.implementation}
            onChange={(e) => setReference(e.target.value)}>
            {others.map((row) => (
              <option key={row.implementation} value={row.implementation}>
                {implementations[row.implementation][0]}
              </option>
            ))}
          </select>
        </p>
        {cli ? (
          <span>{(samples[0].bytes / 1e6).toFixed(2)} MB</span>
        ) : (
          <>
            <noscript>{fixture + ' · ' + (samples[0].bytes / 1e6).toFixed(2) + ' MB'}</noscript>
            <select aria-label="JSON document" value={fixture} onChange={(e) => setFixture(e.target.value)}>
              {jsonFiles.map((row) => (
                <option key={row.fixture} value={row.fixture}>
                  {row.fixture} · {(row.bytes / 1e6).toFixed(2)} MB
                </option>
              ))}
            </select>
          </>
        )}
      </div>
      <div className="timings" aria-live="polite" aria-atomic="true">
        <div className="axes" aria-hidden="true">
          <span>Implementation</span>
          <span>Throughput ↑</span>
          <span>Median ↓</span>
        </div>
        {bars.map(({implementation, value, time}) => {
          const [name, release] = implementations[implementation];
          return (
            <div
              className="result"
              key={implementation}
              data-impl={implementation}
              data-reference={implementation === baseline.implementation}>
              <div className="impl">
                {name} <span>{release}</span>
              </div>
              <div className="scale" aria-hidden="true">
                <div style={{transform: 'scaleX(' + value / max + ')'}} />
              </div>
              <strong>{value.toFixed(2)} GB/s</strong>
              <span className="duration">
                <span className="visually-hidden">Median time </span>
                {time}
              </span>
            </div>
          );
        })}
      </div>
      <div className="conditions">Apple M5 · median of {samples[0].count} runs</div>
      <Method task={task} />
    </section>
  );
}
