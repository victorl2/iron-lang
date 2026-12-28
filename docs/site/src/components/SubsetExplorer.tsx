import {useEffect, useRef, useState} from 'react';
import {Icon} from './Icon';
import {HStack, VStack} from '@astryxdesign/core/Stack';
import source from '@repo/docs/examples/native_subset_sum.iron?raw';

// Each bit selects a weight. Appending sums in this order reproduces the
// table built by subset_sums, including duplicates and the empty subset.
const literal = source.match(/comptime subset_sums\(\[([^\]]+)\]\)/)?.[1];
const weights =
  literal
    ?.replace(/UInt8\((\d+)\)/g, '$1')
    .split(',')
    .map(Number) ?? [];
if (weights.length !== 6 || !weights.every(Number.isInteger))
  throw new Error('Expected six weights in native_subset_sum.iron');
const sums = weights.reduce((list, weight) => list.concat(list.map((sum) => sum + weight)), [0]);

function equation(mask: number) {
  const selected = weights.filter((_, index) => mask & (1 << index));
  return selected.length ? selected.join(' + ') + ' = ' + sums[mask] : 'Empty subset = 0';
}

const offsets: Record<string, number> = {ArrowLeft: -1, ArrowRight: 1, ArrowUp: -8, ArrowDown: 8};

export function SubsetExplorer() {
  const [mask, setMask] = useState(0);
  const [round, setRound] = useState<number | null>(null);
  const table = useRef<HTMLOListElement>(null);
  const count = round === null ? sums.length : 1 << round;

  // subset_sums doubles the table on each pass by adding one weight
  // to every sum in the previous half. Picking a subset stops the replay.
  useEffect(() => {
    if (round === null) return;
    const timer = window.setTimeout(() => setRound(round === weights.length ? null : round + 1), 1000);
    return () => window.clearTimeout(timer);
  }, [round]);

  function select(index: number) {
    setRound(null);
    setMask(index);
  }

  return (
    <section className="subsets">
      <VStack gap={5}>
        <p className="intro">
          Iron computes all 64 sums of these six weights at compile time.{' '}
          <span>Pick weights to make 9, or select a sum to see which weights it uses.</span>
          <noscript>Two subsets add up to 9. They are 4 + 5 and 3 + 4 + 2.</noscript>
        </p>
        <HStack className="weights" role="group" aria-label="Weights" gap={2}>
          {weights.map((weight, index) => (
            <button key={index} aria-pressed={Boolean(mask & (1 << index))} onClick={() => select(mask ^ (1 << index))}>
              {weight}
            </button>
          ))}
        </HStack>
        <HStack gap={3} wrap="wrap" vAlign="center" className="build-sums">
          <button
            onClick={() => {
              if (round !== null) select(0);
              else {
                setMask(0);
                setRound(0);
              }
            }}>
            <Icon name={round === null ? 'play' : 'close'} />
            {round === null ? 'Build table' : 'Stop'}
          </button>
          <output aria-live="polite">
            {round === null
              ? equation(mask) + (sums[mask] === 9 ? ' ✓' : '')
              : round === 0
                ? 'Start with 0'
                : `Add ${weights[round - 1]} to ${count / 2} ${round === 1 ? 'sum' : 'sums'} → ${count} entries`}
          </output>
        </HStack>
        <p className="intro">Switch from Iron to C or assembly below to see where the table ends up in the binary.</p>
      </VStack>
      <ol ref={table} aria-label="Precomputed sums">
        {sums.map((value, index) => (
          <li key={index}>
            <button
              aria-label={equation(index)}
              aria-current={mask === index}
              data-match={value === 9}
              data-new={round !== null && index >= count / 2 && index < count}
              tabIndex={mask === index ? 0 : -1}
              disabled={index >= count}
              onClick={() => select(index)}
              onKeyDown={(event) => {
                const offset = offsets[event.key];
                if (!offset) return;
                event.preventDefault();
                const target = index + offset;
                if (target < 0 || target >= count) return;
                select(target);
                table.current?.querySelectorAll('button')[target].focus();
              }}>
              {index < count ? value : '·'}
            </button>
          </li>
        ))}
      </ol>
    </section>
  );
}
