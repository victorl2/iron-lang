import {readFileSync} from 'node:fs';

// Keep the individual measurements available for download without bundling them
// into the page. The file contains simple, unquoted fields produced by measure.py.
/** @param {string} file */
export function benchmarkMedians(file) {
  const [header, ...rows] = readFileSync(file, 'utf8').trim().split(/\r?\n/);
  if (header !== 'task,fixture,bytes,implementation,samples_ns') throw new Error('Invalid benchmark header');
  return rows.map((row) => {
    const [task, fixture, bytes, implementation, times] = row.split(',');
    const ns = times
      .split(' ')
      .map(Number)
      .sort((a, b) => a - b);
    const count = task === 'filter' || task === 'count' ? 30 : 100;
    if (ns.length !== count || ns.some((n) => !Number.isSafeInteger(n) || n <= 0) || !(Number(bytes) > 0)) {
      throw new Error('Invalid benchmark samples for ' + [task, fixture, implementation].join(' '));
    }
    const median = (ns[count / 2 - 1] + ns[count / 2]) / 2;
    return {task, fixture, bytes: Number(bytes), implementation, count, ns: median};
  });
}
