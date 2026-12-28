import {useEffect, useState} from 'react';
import {CodeBlock} from '@astryxdesign/core/CodeBlock';
import {HStack} from '@astryxdesign/core/Stack';
import sample from '../../content/samples/press.iron?raw';
import {iron} from '../ironLanguage';
import {Icon} from './Icon';
import {usePlayback} from './usePlayback';

const billets = Array.from({length: 8}, (_, i) => i + 1);

/** A visual trace of press.iron. The example itself runs with the release compiler (scripts/test-press.mjs). */
export function StampingPress() {
  const [stride, setStride] = useState(2);
  const [step, setStep] = useState(0);
  const done = step === billets.length;
  const {region, playing, setPlaying} = usePlayback(true, done);
  const stamped = billets.filter((billet) => billet <= step && billet % stride === 0);
  const code = sample.trimEnd().replace('val stride = 2', 'val stride = ' + stride);

  useEffect(() => {
    if (!playing || done) return;
    const timer = window.setTimeout(() => setStep(step + 1), 700);
    return () => window.clearTimeout(timer);
  }, [playing, done, step]);

  return (
    <section ref={region} className="demo">
      <p className="intro">
        The press stamps every {['', 'single', 'second', 'third', 'fourth'][stride]} billet. Change the stride and run
        the loop.
      </p>
      <noscript>The loop stamps every second billet, printing Stamp 2, Stamp 4, Stamp 6 and Stamp 8.</noscript>
      <div className="workbench">
        <HStack gap={2} vAlign="center" role="group" aria-label="Stride" className="stride">
          <span>stride</span>
          {[1, 2, 3, 4].map((value) => (
            <button
              key={value}
              aria-pressed={stride === value}
              onClick={() => {
                setPlaying(false);
                setStep(0);
                setStride(value);
              }}>
              {value}
            </button>
          ))}
        </HStack>
        <HStack className="trace-controls" gap={2} vAlign="center">
          <button
            className="hot"
            onClick={() => {
              if (done) setStep(0);
              setPlaying(!playing);
            }}>
            <Icon name={playing ? 'pause' : 'play'} />
            {playing ? 'Pause' : done ? 'Replay' : step ? 'Resume' : 'Play'}
          </button>
          <button
            disabled={done}
            onClick={() => {
              setPlaying(false);
              setStep(step + 1);
            }}>
            Step
          </button>
          <button
            onClick={() => {
              setPlaying(false);
              setStep(0);
            }}>
            Reset
          </button>
        </HStack>
      </div>
      <figure className="press" aria-label="A press over eight numbered steel billets">
        <svg viewBox="0 0 720 136" aria-hidden="true">
          <defs>
            <pattern id="teeth" width="9" height="8" patternUnits="userSpaceOnUse">
              <path stroke="currentColor" opacity=".4" d="M1 0v5" />
            </pattern>
          </defs>
          <path fill="url(#teeth)" d="M0 8h720v8H0z" />
          <path d="M0 6h720M0 104h720" stroke="currentColor" opacity=".25" />
          {billets.map((billet) => (
            <g
              key={billet}
              transform={`translate(${billet * 90 - 45} 103)`}
              className="billet"
              data-stamped={stamped.includes(billet)}
              data-impact={step === billet && stamped.includes(billet)}>
              <g className="bar">
                <path fill="currentColor" d="M-39 0v-29l9-10h60l9 10V0z" />
                <path fill="#fff" opacity=".21" d="M-39-29l9-10h60l9 10z" />
                <path fill="#000" opacity=".32" d="M-39-5h78v5h-78z" />
                <path
                  fill="var(--ink)"
                  className="brand"
                  d="M-15-24h10v-2h20v5q-10 2-10 8l7 2v3H-9v-3l7-2v-4q-9-1-13-7"
                />
              </g>
              <path
                className="impact"
                stroke="var(--heat)"
                strokeWidth="2"
                d="M-31-50l-16-11m16 1-6-13m68 23 16-11m-16 1 6-13"
              />
              <text y="25" textAnchor="middle" fill="currentColor">
                {billet}
              </text>
            </g>
          ))}
          <g className="carriage" style={{transform: `translateX(${Math.max(step, 1) * 90 - 45}px)`}}>
            <g key={step} className={stamped.includes(step) ? 'strike' : undefined}>
              <path fill="#998c80" d="M-11-12h22v41h-22z" />
              <path fill="#ccbfb5" d="M-11-12h6v41h-6z" />
              <path fill="var(--heat)" d="M-31 41v-8l7-7h48l7 7v8z" />
              <path fill="#ffc698" d="M-31 39h62v2h-62z" />
            </g>
            <path fill="#3a342f" d="M-26 0h52v20h-52z" />
            <path fill="#a9a19a" d="M-26 0h52v2h-52z" />
            <path stroke="var(--heat)" strokeWidth="3" d="M-18 11h5m26 0h5" />
          </g>
        </svg>
      </figure>
      <div className="press-result listing">
        <CodeBlock
          size="sm"
          code={code}
          title="press.iron"
          language={iron}
          hasLanguageLabel={false}
          highlightMode="spans"
          highlightLines={step === 0 ? [2] : step % stride === 0 ? [5, 6] : [5]}
          width="100%"
          container="section"
        />
        <div className="press-log">
          <output aria-live={playing ? 'off' : 'polite'}>
            {step}/8 visited · {stamped.length} stamped
          </output>
          <pre className="trace-output" role="region" aria-label="Program output">
            {stamped.map((billet) => 'Stamp ' + billet).join('\n')}
          </pre>
        </div>
      </div>
    </section>
  );
}
