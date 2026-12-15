import {useCallback, useEffect, useLayoutEffect, useRef, useState} from 'react';
import {Card} from '@astryxdesign/core/Card';
import {Divider} from '@astryxdesign/core/Divider';
import {CodeBlock} from '@astryxdesign/core/CodeBlock';
import {HStack, VStack} from '@astryxdesign/core/Stack';
import {Tab, TabList} from '@astryxdesign/core/TabList';
import {Text} from '@astryxdesign/core/Text';
import {ToggleButton, ToggleButtonGroup} from '@astryxdesign/core/ToggleButton';
import source from '@repo/docs/examples/native_subset_sum.iron?raw';
import excerptMarks from '../../content/hero/marks.json';
import assembly from '../../content/hero/subset_sum.asm.txt?raw';
import generatedC from '../../content/hero/subset_sum.c.txt?raw';
import {asm} from '../asmLanguage';
import {iron} from '../ironLanguage';

type StageId = 'iron' | 'c' | 'asm';
type Mark = 'comptime' | 'simd' | 'fused';

const MARKS: {id: Mark; label: string}[] = [
  {id: 'comptime', label: 'Compile time'},
  {id: 'simd', label: 'SIMD'},
  {id: 'fused', label: 'Fused loop'},
];

type Stage = {
  id: StageId;
  tab: string;
  title: string;
  code: string;
  language: typeof iron | string;
  example?: string;
  /** What the stage is, shown when nothing is highlighted. */
  about: string;
  /** For each highlight: the lines it marks in this stage and what they show. */
  marks: Record<Mark, {lines: number[]; says: string}>;
};

/**
 * The lines of the Iron program a highlight marks, found by what they say, so
 * that an edit of the example moves the marks with it. A highlight whose
 * lines are no longer there stops the build instead of marking other lines.
 */
function sourceLines(...finders: ((lines: string[]) => number[])[]): number[] {
  const lines = source.split('\n');
  return finders.flatMap(find => {
    const found = find(lines);
    if (found.length === 0) throw new Error('a highlight of the hero program matches no line of native_subset_sum.iron');
    return found;
  });
}
const having = (text: string) => (lines: string[]) =>
  lines.flatMap((line, index) => (line.includes(text) ? [index + 1] : []));
/** The function that follows a directive: from the directive to its closing brace. */
const functionAfter = (directive: string) => (lines: string[]) => {
  const start = lines.findIndex(line => line.startsWith(directive));
  const end = lines.findIndex((line, index) => index > start && line === '}');
  return start < 0 || end < 0 ? [] : Array.from({length: end - start + 1}, (_, offset) => start + 1 + offset);
};

/*
 * The C and the assembly are excerpts of real compiler output, and the lines
 * marked in them come with the excerpts: content/hero/README.md.
 */
const STAGES: Stage[] = [
  {
    id: 'iron',
    tab: 'Iron',
    title: 'subset_sum.iron',
    code: source,
    language: iron,
    example: 'native_subset_sum',
    about: 'Six weights: how many subsets weigh exactly 9, and what is the best fit under 25?',
    marks: {
      comptime: {
        lines: sourceLines(having('comptime ')),
        says: 'subset_sums runs in the compiler. The program starts with all 64 sums in it.',
      },
      simd: {
        lines: sourceLines(having('count_exact(SUMS'), functionAfter('//iron:multiversion')),
        says: 'One vector holds all 64 sums. Each CPU level gets its own copy of count_exact, picked on the first call.',
      },
      fused: {
        lines: sourceLines(having('.filter('), having('//iron:fusible')),
        says: 'Written as two calls, run as one loop with no list in between.',
      },
    },
  },
  {
    id: 'c',
    tab: 'Generated C',
    title: 'subset_sum.c, excerpts',
    code: generatedC,
    language: 'c',
    about: 'What iron build --emit-c writes for the program.',
    marks: {
      comptime: {
        lines: excerptMarks.c.comptime,
        says: 'The table arrives as a constant array of 64 bytes. Nothing computes it at run time.',
      },
      simd: {
        lines: excerptMarks.c.simd,
        says: 'The AVX2 copy of count_exact: load, compare and count work on 64 lanes at once.',
      },
      fused: {
        lines: excerptMarks.c.fused,
        says: 'One for loop takes each sum through the filter and the reduce.',
      },
    },
  },
  {
    id: 'asm',
    tab: 'Assembly',
    title: 'x86-64 release build, excerpts',
    code: assembly,
    language: asm,
    about: 'The AVX2 copy of count_exact and the loop of main, disassembled from the release binary.',
    marks: {
      comptime: {
        lines: excerptMarks.asm.comptime,
        says: 'The loop reads the table straight from the binary: 0x40 is its 64 entries.',
      },
      simd: {
        lines: excerptMarks.asm.simd,
        says: 'Two compares test all 64 subsets, and popcnt counts the matches.',
      },
      fused: {
        lines: excerptMarks.asm.fused,
        says: 'The same single loop: load a sum, call the filter, call the reduce.',
      },
    },
  },
];

const HIDDEN = {display: 'none'} as const;
const EASE = 'cubic-bezier(0.2, 0.7, 0.2, 1)';
/** The code scrolls past this height: the C and the assembly fit in it, the longer source scrolls. */
const CODE_HEIGHT = 'calc(var(--spacing-4) * 23.25)';
/** The code area never gets shorter than this, so the panel keeps its size from stage to stage. */
const FRAME_HEIGHT = 'calc(var(--spacing-4) * 26)';
const useBrowserLayoutEffect = typeof window === 'undefined' ? useEffect : useLayoutEffect;

function usePrefersReducedMotion(): boolean {
  const [isReduced, setIsReduced] = useState(false);
  useEffect(() => {
    const query = window.matchMedia('(prefers-reduced-motion: reduce)');
    setIsReduced(query.matches);
    const onChange = () => setIsReduced(query.matches);
    query.addEventListener('change', onChange);
    return () => query.removeEventListener('change', onChange);
  }, []);
  return isReduced;
}

/** Runs of consecutive line numbers: [5, 9, 10] is 5 and 9 to 10. */
function runsOf(lines: number[]): [number, number][] {
  const runs: [number, number][] = [];
  for (const line of lines) {
    const last = runs[runs.length - 1];
    if (last && line === last[1] + 1) last[1] = line;
    else runs.push([line, line]);
  }
  return runs;
}

/** The part of the frame the code scrolls in, and where the marked lines are in it. */
type Geometry = {
  x: number;
  y: number;
  width: number;
  height: number;
  brackets: {top: number; bottom: number}[];
  hasMoreBelow: boolean;
};

/** The element the code scrolls in: the nearest scrolling ancestor of a code line. */
function scrollerOf(line: Element, frame: Element): HTMLElement | null {
  for (let node = line.parentElement; node && node !== frame; node = node.parentElement) {
    const overflow = getComputedStyle(node).overflowY;
    if (overflow === 'auto' || overflow === 'scroll') return node;
  }
  return null;
}

/**
 * Drawn over the code: a bracket beside each run of marked lines, a hairline
 * that passes down once when the stage changes, and a fade where code
 * continues below.
 */
function CodeOverlay({geometry, drawKey, scanKey, isStill}: {geometry: Geometry | null; drawKey: string; scanKey: string; isStill: boolean}) {
  const brackets = useRef<SVGGElement>(null);
  const scan = useRef<SVGRectElement>(null);
  const isFirstScan = useRef(true);
  const isReady = geometry != null;

  // The brackets draw themselves when the highlight or the stage changes.
  useEffect(() => {
    if (!isReady || isStill) return;
    const drawn = Array.from(brackets.current?.children ?? []).map((path, index) =>
      path.animate([{strokeDashoffset: 1}, {strokeDashoffset: 0}], {duration: 420, delay: 120 + index * 80, easing: EASE, fill: 'backwards'}),
    );
    return () => drawn.forEach(each => each.cancel());
  }, [drawKey, isReady, isStill]);

  useEffect(() => {
    if (isFirstScan.current) {
      isFirstScan.current = false;
      return;
    }
    const line = scan.current;
    if (!line || !geometry || isStill) return;
    const pass = line.animate(
      [
        {transform: 'translateY(0)', opacity: 0},
        {opacity: 1, offset: 0.15},
        {opacity: 1, offset: 0.8},
        {transform: `translateY(${geometry.height}px)`, opacity: 0},
      ],
      {duration: 520, easing: EASE},
    );
    return () => pass.cancel();
    // Only a change of stage starts a pass.
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [scanKey, isStill]);

  if (!geometry) return null;
  return (
    <svg
      aria-hidden="true"
      width={geometry.width}
      height={geometry.height}
      style={{
        position: 'absolute',
        left: geometry.x,
        top: geometry.y,
        overflow: 'hidden',
        pointerEvents: 'none',
        color: 'var(--color-accent)',
      }}>
      <defs>
        <linearGradient id="hero-scan" x1="0" x2="1" y1="0" y2="0">
          <stop offset="0" stopColor="currentColor" stopOpacity="0" />
          <stop offset="0.5" stopColor="currentColor" stopOpacity="1" />
          <stop offset="1" stopColor="currentColor" stopOpacity="0" />
        </linearGradient>
        <linearGradient id="hero-more" x1="0" x2="0" y1="0" y2="1">
          <stop offset="0" style={{stopColor: 'var(--color-syntax-background)'}} stopOpacity="0" />
          <stop offset="1" style={{stopColor: 'var(--color-syntax-background)'}} stopOpacity="1" />
        </linearGradient>
      </defs>
      <g ref={brackets} fill="none" stroke="currentColor" strokeWidth="1.5" strokeLinecap="round" strokeLinejoin="round">
        {geometry.brackets.map(({top, bottom}, index) => (
          <path
            key={index}
            d={`M 9.5 ${top + 2.5} H 5.5 V ${bottom - 2.5} H 9.5`}
            pathLength={1}
            strokeDasharray="1"
          />
        ))}
      </g>
      <rect
        y={geometry.height - 44}
        width="100%"
        height="44"
        fill="url(#hero-more)"
        style={{opacity: geometry.hasMoreBelow ? 1 : 0, transition: isStill ? 'none' : `opacity 200ms ${EASE}`}}
      />
      <rect ref={scan} width="100%" height="2" fill="url(#hero-scan)" style={{opacity: 0}} />
    </svg>
  );
}

/**
 * The hero's program, followed through the compiler: its source, the C
 * generated from it and the machine code, with the two things the compiler
 * did for it (compile-time evaluation, loop fusion) marked in each.
 */
export function HeroProgram() {
  const [stageId, setStageId] = useState<StageId>('iron');
  const [mark, setMark] = useState<Mark | null>('comptime');
  const [geometry, setGeometry] = useState<Geometry | null>(null);
  const frame = useRef<HTMLDivElement>(null);
  const isStill = usePrefersReducedMotion();
  const stage = STAGES.find(each => each.id === stageId) ?? STAGES[0];
  const lines = mark ? stage.marks[mark].lines : [];
  const lineKey = lines.join(',');

  const measure = useCallback((): HTMLElement | null => {
    const root = frame.current;
    const shown = root?.querySelector(`[data-stage="${stageId}"]`);
    const anyLine = shown?.querySelector('[data-line]');
    const scroller = root && anyLine ? scrollerOf(anyLine, root) : null;
    if (!root || !shown || !scroller) {
      setGeometry(null);
      return null;
    }
    const outer = root.getBoundingClientRect();
    const inner = scroller.getBoundingClientRect();
    const brackets = runsOf(lineKey ? lineKey.split(',').map(Number) : []).flatMap(([first, last]) => {
      const top = shown.querySelector(`[data-line="${first}"]`)?.getBoundingClientRect();
      const bottom = shown.querySelector(`[data-line="${last}"]`)?.getBoundingClientRect();
      return top && bottom ? [{top: top.top - inner.top, bottom: bottom.bottom - inner.top}] : [];
    });
    setGeometry({
      x: inner.left - outer.left,
      y: inner.top - outer.top,
      width: scroller.clientWidth,
      height: scroller.clientHeight,
      brackets,
      hasMoreBelow: scroller.scrollTop + scroller.clientHeight < scroller.scrollHeight - 4,
    });
    return scroller;
  }, [stageId, lineKey]);

  useBrowserLayoutEffect(() => {
    const scroller = measure();
    if (!scroller) return;
    // Bring the first marked line into view when it is outside the frame.
    const first = lineKey ? frame.current?.querySelector(`[data-stage="${stageId}"] [data-line="${lineKey.split(',')[0]}"]`) : null;
    if (first) {
      const line = first.getBoundingClientRect();
      const view = scroller.getBoundingClientRect();
      if (line.top < view.top || line.bottom > view.bottom - 44) {
        scroller.scrollTo({top: scroller.scrollTop + line.top - view.top - 48, behavior: isStill ? 'auto' : 'smooth'});
      }
    }
    const onChange = () => measure();
    scroller.addEventListener('scroll', onChange, {passive: true});
    window.addEventListener('resize', onChange);
    document.fonts?.ready.then(onChange);
    return () => {
      scroller.removeEventListener('scroll', onChange);
      window.removeEventListener('resize', onChange);
    };
  }, [measure, stageId, lineKey, isStill]);

  return (
    <Card padding={0} style={{overflow: 'hidden'}}>
      <VStack gap={0}>
        <HStack paddingInline={2}>
          <TabList value={stageId} onChange={value => setStageId(value as StageId)} size="sm">
            {STAGES.map(each => (
              <Tab key={each.id} value={each.id} label={each.tab} />
            ))}
          </TabList>
        </HStack>
        <Divider />

        <VStack ref={frame} gap={0} style={{position: 'relative', minHeight: FRAME_HEIGHT, background: 'var(--color-syntax-background)'}}>
          {/* Every stage stays in the page; only the chosen one shows. */}
          {STAGES.map(each => (
            <VStack key={each.id} data-stage={each.id} style={each.id === stageId ? undefined : HIDDEN}>
              <CodeBlock
                code={each.code.replace(/\n+$/, '')}
                language={each.language}
                title={each.title}
                hasLanguageLabel={false}
                highlightMode="spans"
                highlightLines={mark ? each.marks[mark].lines : undefined}
                size="sm"
                width="100%"
                container="section"
                maxHeight={CODE_HEIGHT}
                data-example={each.example}
              />
            </VStack>
          ))}
          <CodeOverlay geometry={geometry} drawKey={`${stageId}:${lineKey}`} scanKey={stageId} isStill={isStill} />
        </VStack>

        <Divider />
        <HStack gap={3} vAlign="center" padding={3} wrap="wrap">
          <ToggleButtonGroup
            label="Highlight what the compiler did"
            value={mark}
            onChange={value => setMark(typeof value === 'string' ? (value as Mark) : null)}
            size="sm">
            {MARKS.map(each => (
              <ToggleButton key={each.id} value={each.id} label={each.label} />
            ))}
          </ToggleButtonGroup>
          <Text type="supporting" color="secondary" textWrap="pretty" style={{flex: '1 1 220px', minHeight: '2lh'}}>
            {mark ? stage.marks[mark].says : stage.about}
          </Text>
        </HStack>

        <Divider />
        <HStack gap={3} vAlign="center" padding={3} paddingInline={4} wrap="wrap">
          <Text type="supporting" color="secondary">
            Prints
          </Text>
          <Text type="code">exactly 9: 2 subsets, best fit under 25: 24</Text>
        </HStack>
      </VStack>
    </Card>
  );
}
