import {useEffect} from 'react';
import {HStack} from '@astryxdesign/core/Stack';
import {Icon} from './Icon';
import {usePlayback} from './usePlayback';

type Moment = {
  caption: string;
  lines: string[];
  // Each row keeps its place while its value changes.
  rows: {label: string; value: string; fraction: number}[];
};

const memory = [
  ['No buffers exist when main starts.', 'func main()'],
  ['The local buffer lives on the stack.', 'val local ='],
  ['Iron allocates big on the heap. The defer statement schedules its cleanup.', 'val big =', 'defer free big'],
  ['The cache owns a shared buffer. The watcher holds a weak reference.', 'val cache =', 'val watcher ='],
  [
    'The weak reference upgrades successfully. All three buffers are live.',
    'val alive =',
    'if alive',
    'println("{local.name}',
  ],
  ['The deferred free runs first and drops the heap buffer.', 'defer free big', 'drop {', 'println("drop'],
  ['The last owner releases the shared buffer.', 'drop {', 'println("drop'],
  ['The local buffer drops as main returns.', 'drop {', 'println("drop'],
] as const;

const fib = [1, 1];
while (fib.length < 40) fib.push(fib.at(-1)! + fib.at(-2)!);

function lifetime(step: number): Moment {
  const [caption, ...lines] = memory[step];
  return {
    caption,
    lines,
    rows: ['local', 'big', 'cache'].map((label, index) => {
      const live = step > index && step < [7, 5, 6][index];
      return {label, value: live ? 'live' : step <= index ? '—' : 'dropped', fraction: live ? 1 : 0};
    }),
  };
}

// One illustrative partition, independent of the runtime's thread scheduling.
function workers(step: number): Moment {
  let hits = 0;
  const rows = Array.from({length: 4}, (_, index) => {
    const start = 250 * index;
    const checked = Math.min(250, Math.max(0, step * 25 - index * 8));
    let count = 0;
    for (let i = start; i < start + checked; i++) if (i % 7 === 0) count++;
    hits += count;
    return {label: start + '–' + (start + 249), value: String(count), fraction: checked / 250};
  });
  return {
    caption: step
      ? `The locked counter has recorded ${hits} multiples of 7, including zero. Each bar shows how much of a range is complete.`
      : 'One possible split across four workers. Each worker counts multiples of 7 in its range.',
    lines: ['range(1000) parallel', 'i % 7', 'val guard', 'guard.set'],
    rows,
  };
}

function fibonacci(step: number): Moment {
  const n = step + 1;
  return {
    caption: n < 3 ? 'The table starts with two ones.' : `fib(${n}) = ${fib[n - 3]} + ${fib[n - 2]} = ${fib[n - 1]}`,
    lines: ['val FIB', n < 3 ? 'var table =' : 'table[i + 2]'],
    rows: [{label: `FIB[${step}]`, value: String(fib[step]), fraction: n / 40}],
  };
}

const words = ['iron', 'map', 'iron', 'set', 'iron'];
function frequencies(step: number): Moment {
  return {
    caption: step ? `Read “${words[step - 1]}” and increment its count.` : 'The map starts empty.',
    lines: step ? ['for word in', 'counts.put'] : ['var counts ='],
    rows: ['iron', 'map', 'set'].map((label) => {
      const count = words.slice(0, step).filter((word) => word === label).length;
      return {label, value: String(count), fraction: count / 3};
    }),
  };
}

const examples = {
  memory: {name: 'Buffer lifetimes', last: memory.length - 1, ms: 1400, at: lifetime},
  concurrency: {name: 'Parallel ranges', last: 11, ms: 500, at: workers},
  comptime: {name: 'Build the table', last: 39, ms: 300, at: fibonacci},
  collections: {name: 'Count words', last: words.length, ms: 1100, at: frequencies},
};

const cases = {
  failure: [
    {
      label: '250',
      lines: ['Result.Ok(n) ->', 'return Result.Ok(n)', 'return Result.Ok("{n}', 'Result.Ok(lots)'],
      result: 'Ok → 250 lots',
    },
    {
      label: '2500',
      lines: ['if n >', 'return Result.Err(OrderError.TooLarge', 'OrderError.TooLarge(n) ->'],
      result: 'TooLarge → 2500 is over the limit',
    },
    {
      label: '25o',
      lines: ['OrderError.BadQuantity(text,', 'OrderError.BadQuantity(what,'],
      result: 'BadQuantity → 25o is not a number',
    },
  ],
  networking: [
    {
      label: 'GET /health',
      lines: ['request.path ==', 'json_response(200', 'HttpConnection.send_response'],
      result: '200  {"status":"ok"}',
    },
    {
      label: 'GET /',
      lines: ['json_response(404', 'request.path ==', 'HttpConnection.send_response'],
      result: '404  {"error":"not found"}',
    },
  ],
};

export type ExampleId = keyof typeof examples | keyof typeof cases;

// Resolve highlights in the actual displayed source at build time. In
// particular, the released HTTP service can differ from the checkout.
export function traceLines(id: ExampleId, code: string): number[][] {
  const source = code.split('\n');
  const frames =
    id === 'failure' || id === 'networking'
      ? cases[id]
      : Array.from({length: examples[id].last + 1}, (_, i) => examples[id].at(i));
  return frames.map(({lines}) =>
    lines.map((snippet) => {
      const line = source.findIndex((text) => text.includes(snippet));
      if (line < 0) throw new Error(`Missing ${id} example highlight: ${snippet}`);
      return line + 1;
    }),
  );
}

type Props = {id: ExampleId; active: boolean; step: number; setStep: (value: number) => void};

export function ExampleTrace({id, active, step, setStep}: Props) {
  const model = id === 'failure' || id === 'networking' ? null : examples[id];
  const done = step === model?.last;
  const {region, playing, setPlaying} = usePlayback(active, done);
  useEffect(() => {
    if (!active || !model || !playing || done) return;
    const timer = window.setTimeout(() => setStep(step + 1), model.ms);
    return () => window.clearTimeout(timer);
  }, [active, model, step, setStep, playing, done]);

  if (id === 'failure' || id === 'networking') {
    const choices = cases[id];
    return (
      <section className="trace">
        <h3>{id === 'failure' ? 'Choose an order quantity' : 'Simulate a request'}</h3>
        <HStack gap={2} wrap="wrap">
          {choices.map(({label}, i) => (
            <button aria-pressed={step === i} key={label} onClick={() => setStep(i)}>
              {label}
            </button>
          ))}
        </HStack>
        <output>
          <span key={step}>{choices[step].result}</span>
        </output>
      </section>
    );
  }
  if (!model) return null;
  const {caption, rows} = model.at(step);
  return (
    <section ref={region} className="trace">
      <h3 className="trace-name">{model.name}</h3>
      {id === 'memory' ? (
        <div className="lifetimes">
          {rows.map(({label, value, fraction}, i) => (
            <div key={label} data-live={Boolean(fraction)}>
              <span>{['Stack', 'Heap', 'Shared'][i]}</span>
              <code>{label}</code>
              <meter min={0} max={1} value={fraction} aria-label={label + ' allocated'} />
              {value === '—' ? 'pending' : value}
            </div>
          ))}
        </div>
      ) : (
        <>
          {id === 'concurrency' && (
            <p className="workers">
              <span>Range</span>
              <span>Progress</span>
              <span>Hits</span>
            </p>
          )}
          {rows.map(({label, value, fraction}) => (
            <p key={label}>
              {label}
              <meter min={0} max={1} value={fraction} aria-label={label} />
              {value}
            </p>
          ))}
        </>
      )}
      <HStack gap={3} vAlign="center">
        <button
          onClick={() => {
            if (done) setStep(0);
            setPlaying(!playing);
          }}>
          <Icon name={playing ? 'pause' : 'play'} />
          {playing ? 'Pause' : done ? 'Replay' : 'Play'}
        </button>
        <input
          type="range"
          min={0}
          max={model.last}
          value={step}
          aria-label={model.name}
          onChange={(event) => {
            setPlaying(false);
            setStep(Number(event.target.value));
          }}
        />
      </HStack>
      <output aria-live={playing ? 'off' : 'polite'}>{caption}</output>
    </section>
  );
}
