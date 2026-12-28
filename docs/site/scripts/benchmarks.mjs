import {execFileSync} from 'node:child_process';

/** @typedef {{written_in: string, files: string[]}} HotPath */
/** @typedef {{ratio: number, ci95: number[], verdict: 'faster' | 'slower' | 'inconclusive', same_tier: boolean}} Comparison */
/**
 * @typedef {{id: string, iron: boolean, name: string, language: string, version: string, compiler: string | null, flags: string,
 *   allocator: string, cpu_target: string | null, stripped_bytes: number, tier: string, hot_path: HotPath, coded_bytes: number | null,
 *   wall_ns_median: number, wall_ns_ci95: number[], peak_rss_bytes_median: number, samples_ns?: number[],
 *   iron_against_it: Comparison | null}} Row
 */
/** @typedef {{name: string, required: unknown, observed: unknown, ok: boolean}} Gate */
/**
 * @typedef {{id: string, suite: string, suite_title: string, workload: string, title: string,
 *   machine: {cpu: string, system: string, system_version: string, architecture: string}, iron_version: string, captured_at: string,
 *   measurement_tier: string, gates: Gate[], session: {runs: number, warmup: number, pinned_cpu: number | null},
 *   bytes: number, repeat: number, caveats: string[], rows: Row[]}} Run
 */

/**
 * The runs the page shows, read from the receipts by bench/site/export.py.
 * @param {string} script
 * @returns {{schema: string, runs: Run[]}}
 */
export function benchmarkData(script) {
  return JSON.parse(execFileSync('python3', [script], {encoding: 'utf8', maxBuffer: 1 << 28}));
}

/** The same without the single samples, which only the download holds. @param {Run[]} runs @returns {Run[]} */
export function withoutSamples(runs) {
  return runs.map((run) => ({...run, rows: run.rows.map(({samples_ns, ...row}) => row)}));
}

/**
 * What is wrong with the section as it is shown for one run: a ratio, time,
 * machine or state that is not the receipt's, or any number that is not in it.
 * @param {Element} section
 * @param {Run} run
 * @param {string} [reference] the id of the chosen reference
 * @returns {string[]}
 */
export function sectionErrors(section, run, reference) {
  const errors = [];
  const others = run.rows.filter((row) => !row.iron);
  const baseline = others.find((row) => row.id === reference) ?? others[0];
  const text = (/** @type {string} */ selector) => section.querySelector(selector)?.textContent ?? '';
  const expect = (/** @type {string} */ what, /** @type {string} */ found, /** @type {string} */ part) => {
    if (!found.includes(part)) errors.push(`${run.id}: the ${what} is ${JSON.stringify(found)}, the receipt has ${JSON.stringify(part)}`);
  };
  const against = baseline.iron_against_it;
  expect('ratio', text('.scenario output'), against.ratio.toFixed(2) + '×');
  expect('machine', text('.conditions'), `${run.machine.cpu}, ${run.machine.system} ${run.machine.system_version}`);
  expect('state', text('.conditions'), run.measurement_tier);
  expect('group', text('.origin'), run.rows.find((row) => row.iron).hot_path.written_in === 'runtime-c' ? 'implemented in C' : 'written in Iron');
  const shown = [...section.querySelectorAll('.result')];
  if (shown.length !== run.rows.length) errors.push(`${run.id}: ${shown.length} rows for ${run.rows.length} results`);
  for (const row of run.rows) {
    const line = shown.find((item) => item.getAttribute('data-id') === row.id)?.textContent ?? '';
    for (const part of [row.name, (row.wall_ns_median / 1e6).toFixed(2) + ' ms', row.tier]) expect('row of ' + row.id, line, part);
  }
  // Take away every phrase the receipt gives: no digit may be left.
  const ms = (/** @type {number} */ ns) => (ns / 1e6).toFixed(2);
  const phrases = [
    `${run.machine.cpu}, ${run.machine.system} ${run.machine.system_version}`,
    `Iron ${run.iron_version.split('+')[0]}`,
    `median of ${run.session.runs} runs`,
    `after ${run.session.warmup} warm-up rounds`,
    `over ${run.repeat} passes`,
    run.captured_at.slice(0, 10),
    ...run.caveats,
    ...run.gates.map((gate) => `${gate.name} (${String(gate.observed)}, required ${String(gate.required)})`),
  ];
  for (const row of run.rows) {
    const [low, high] = row.wall_ns_ci95;
    phrases.push(`${row.name} ${row.version}: ${row.flags}`, `, for ${row.cpu_target}`, `(${row.hot_path.files.join(', ')})`);
    phrases.push(`Median ${ms(row.wall_ns_median)} ms, 95 % interval ${ms(low)} to ${ms(high)}`, `${ms(row.wall_ns_median)} ms`);
    phrases.push(`${(run.bytes / row.wall_ns_median).toFixed(2)} GB/s`, row.name);
    if (row.coded_bytes) phrases.push(`Compressed size ${(row.coded_bytes / 1e6).toFixed(2)} MB`);
  }
  phrases.push(`${against.ratio.toFixed(2)}×`);
  const visible = /** @type {Element} */ (section.cloneNode(true));
  // The names of the other workloads are in the buttons and the selects.
  for (const item of visible.querySelectorAll('button, select, noscript')) item.remove();
  let left = visible.textContent ?? '';
  for (const phrase of phrases.sort((a, b) => b.length - a.length)) left = left.replaceAll(phrase, ' ');
  for (const [part] of left.matchAll(/.{0,20}\d.{0,20}/g)) errors.push(`${run.id}: the page shows ${JSON.stringify(part)}, which is not in the receipt`);
  return errors;
}
