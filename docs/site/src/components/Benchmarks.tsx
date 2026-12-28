import {useState} from 'react';
import type {Run} from '../../scripts/benchmarks.mjs';
import {GITHUB_REPO} from '../site';

// Every name and number below comes from the receipts (bench/site/export.py).
// The build stops when the page shows a number they do not hold.
const all = __IRON_BENCHMARKS__;
const iron = (run: Run) => run.rows.find((row) => row.iron)!;
const inC = (run: Run) => iron(run).hot_path.written_in === 'runtime-c';
// What Iron code does comes first; the C of the standard library is a group of its own.
const runs = [...all.filter((run) => !inC(run)), ...all.filter(inC)];
const groupOf = (run: Run) => run.suite + (inC(run) ? '.c' : '');
const groups = [...new Map(runs.map((run) => [groupOf(run), run])).values()];
const machineOf = ({machine}: Run) => `${machine.cpu}, ${machine.system} ${machine.system_version}`;
const ms = (ns: number) => (ns / 1e6).toFixed(2);

const writtenIn: Record<string, string> = {
  'iron-safe': 'safe Iron',
  'iron-unchecked': 'Iron with unchecked code',
  'runtime-c': 'C of the standard library',
};

function Method({run}: {run: Run}) {
  const missed = run.gates.filter((gate) => !gate.ok);
  return (
    <details className="method">
      <summary>Method and data</summary>
      <p>
        All programs of a workload are measured in one session on one machine, in alternating order, after{' '}
        {run.session.warmup} warm-up rounds. Before anything is timed they have to print the same bytes, and every timed
        run is checked again. The time is that of the whole process, over{' '}
        {run.repeat === 1 ? 'one pass' : `${run.repeat} passes`} of the input. Bars show input
        size divided by median time. The speed is the median time of the reference divided by that of Iron: below one, Iron
        is slower.
      </p>
      <p>
        A result is publishable when the machine was quiet, with at least ten rounds and, where the system allows it,
        pinned to one processor.{' '}
        {missed.length === 0
          ? 'This one is.'
          : 'This one is exploratory. Not met: ' +
            missed.map((gate) => `${gate.name} (${String(gate.observed)}, required ${String(gate.required)})`).join('; ') +
            '.'}
      </p>
      <p>
        “Idiomatic safe” means that the code that does the work is written in the safe part of the language. Everything
        else is “unchecked”, C of the standard library included.
      </p>
      {run.rows.map((row) => (
        <p key={row.id}>
          {row.name} {row.version}: {row.flags}
          {row.cpu_target ? `, for ${row.cpu_target}` : ''}. Work done in {writtenIn[row.hot_path.written_in] ?? row.hot_path.written_in}
          {row.hot_path.files.length > 0 && ` (${row.hot_path.files.join(', ')})`}. Median {ms(row.wall_ns_median)} ms, 95 %
          interval {ms(row.wall_ns_ci95[0])} to {ms(row.wall_ns_ci95[1])}.
          {row.coded_bytes ? ` Compressed size ${(row.coded_bytes / 1e6).toFixed(2)} MB.` : ''}
        </p>
      ))}
      {run.caveats.map((caveat) => (
        <p key={caveat}>{caveat}.</p>
      ))}
      <p>
        <a href={GITHUB_REPO + '/tree/main/bench/site'}>Reproduce the run</a>
        {' · '}
        <a href="/benchmarks.json" download="iron-benchmarks.json">
          All samples (JSON)
        </a>
      </p>
    </details>
  );
}

export function Benchmarks() {
  const [id, setId] = useState(runs[0].id);
  const [reference, setReference] = useState('');
  const run = runs.find((item) => item.id === id)!;
  const group = runs.filter((item) => groupOf(item) === groupOf(run));
  const here = group.filter((item) => machineOf(item) === machineOf(run));
  const machines = group.filter((item) => item.workload === run.workload);
  const others = run.rows.filter((row) => !row.iron);
  const baseline = others.find((row) => row.id === reference) ?? others[0];
  const {ratio, verdict} = baseline.iron_against_it!;
  // All programs receive the same input. Speed is inversely proportional to time.
  const speed = (ns: number) => run.bytes / ns;
  const max = Math.max(...run.rows.map((row) => speed(row.wall_ns_median)));
  const size = (item: Run) => (item.bytes / item.repeat / 1e6).toFixed(2) + ' MB';
  return (
    <section id="benchmarks" className="chapter" tabIndex={-1} aria-labelledby="benchmark-title">
      <h2 id="benchmark-title">benchmarks</h2>
      <div className="workloads" role="group" aria-label="Benchmark suite">
        {groups.map((first) => (
          <button
            key={groupOf(first)}
            type="button"
            aria-pressed={groupOf(first) === groupOf(run)}
            onClick={() => setId(first.id)}>
            {first.suite_title}
          </button>
        ))}
      </div>
      <p className="origin">
        {inC(run) ? 'Standard library implemented in C' : 'Work written in Iron'}
        {!runs.some((item) => !inC(item)) && '. No workload here does its work in Iron code yet.'}
      </p>
      <div className="scenario">
        <p>
          {verdict === 'inconclusive' ? 'No measurable difference' : verdict === 'faster' ? 'Faster' : 'Slower'}: Iron runs at{' '}
          <output>{ratio.toFixed(2)}×</output> the speed of <noscript>{baseline.name}</noscript>
          <select
            aria-label="Reference implementation"
            value={baseline.id}
            onChange={(e) => setReference(e.target.value)}>
            {others.map((row) => (
              <option key={row.id} value={row.id}>
                {row.name}
              </option>
            ))}
          </select>
        </p>
        <noscript>{run.title + ' · ' + size(run)}</noscript>
        <select aria-label="Workload" value={run.id} onChange={(e) => setId(e.target.value)}>
          {here.map((item) => (
            <option key={item.id} value={item.id}>
              {item.title} · {size(item)}
            </option>
          ))}
        </select>
      </div>
      <div className="timings" aria-live="polite" aria-atomic="true">
        <div className="axes" aria-hidden="true">
          <span>Implementation</span>
          <span>Throughput ↑</span>
          <span>Median ↓</span>
        </div>
        {run.rows.map((row) => (
          <div
            className="result"
            key={row.id}
            data-id={row.id}
            data-impl={row.iron ? 'iron' : row.id}
            data-reference={row.id === baseline.id}>
            <div className="impl">
              {row.name}{' '}
              <span className="kind">
                {writtenIn[row.hot_path.written_in] ?? row.hot_path.written_in}, {row.tier}
              </span>
            </div>
            <div className="scale" aria-hidden="true">
              <div style={{transform: 'scaleX(' + speed(row.wall_ns_median) / max + ')'}} />
            </div>
            <strong>{speed(row.wall_ns_median).toFixed(2)} GB/s</strong>
            <span className="duration">
              <span className="visually-hidden">Median time </span>
              {ms(row.wall_ns_median)} ms
            </span>
          </div>
        ))}
      </div>
      <div className="conditions">
        {machines.length > 1 ? (
          <>
            <noscript>{machineOf(run)}</noscript>
            <select aria-label="Machine" value={run.id} onChange={(e) => setId(e.target.value)}>
              {machines.map((item) => (
                <option key={item.id} value={item.id}>
                  {machineOf(item)}
                </option>
              ))}
            </select>
            <span className="visually-hidden">{machineOf(run)}</span>
          </>
        ) : (
          machineOf(run)
        )}
        {' · '}Iron {run.iron_version.split('+')[0]} · median of {run.session.runs} runs · {run.captured_at.slice(0, 10)} ·{' '}
        {run.measurement_tier}
      </div>
      <Method run={run} />
    </section>
  );
}
