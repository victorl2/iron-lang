import {useEffect, useRef} from 'react';
import {usePrefersReducedMotion} from './usePrefersReducedMotion';

const width = 560;
const height = 536;
const turn = 2 * Math.PI;

// Project a loop of filings between two magnetic poles, tilted towards us.
function point(angle: number, t: number, spread: number) {
  const azimuth = angle + 0.14 * Math.sin(2 * t) + 0.18 * Math.cos(t);
  const radius = (207 + spread * 44) * (0.96 + 0.07 * Math.sin(3 * azimuth));
  const ring = Math.sin(t) ** 2 * radius;
  const x = ring * Math.cos(azimuth);
  const y = (149 + 0.68 * radius * Math.sin(t)) * Math.cos(t);
  const z = ring * Math.sin(azimuth);
  const vertical = y * Math.cos(0.34) - z * Math.sin(0.34);
  const depth = y * Math.sin(0.34) + z * Math.cos(0.34);
  const scale = 1 + depth / 1700;
  return {
    x: width / 2 + (x * Math.cos(1.02) - vertical * Math.sin(1.02)) * scale,
    y: height / 2 + (x * Math.sin(1.02) + vertical * Math.cos(1.02)) * scale,
    depth,
  };
}

// A fixed seed keeps the silhouette stable when the window or motion preference changes.
// The dense field is painted just once. Only the occasional glints move.
function filings(ctx: CanvasRenderingContext2D) {
  let seed = 1473;
  function random() {
    seed = (Math.imul(seed, 1664525) + 1013904223) >>> 0;
    return seed / 4294967296;
  }
  const loops = [];
  for (let i = 0; i < 213; i++) {
    const angle = (i * turn) / 213;
    const spread = (random() + random() + random() - 1.5) * 1.1;
    const power = (0.29 + random() ** 3) * 0.76;
    ctx.strokeStyle =
      random() < 0.55 ? '#ff6226' : random() < 0.69 ? '#e64a11' : random() < 0.5 ? '#f9824c' : '#ffa26c';
    let t = random() * 0.06;
    loops.push({angle, spread});
    for (let j = 0; j < 140; j++) {
      t += turn / 140;
      const tick = t + 0.022 * (random() - 0.5);
      const a = point(angle, tick, spread);
      const b = point(angle, tick + 0.013 + random() * 0.023, spread);
      const defocus = 1 + spread ** 2 * 14;
      const dx = defocus * (random() - 0.5);
      const dy = defocus * (random() - 0.5);
      const light = power * random() ** 2 * (0.6 + 0.4 * Math.sin(j * 0.19 + angle * 5));
      ctx.globalAlpha = Math.min(1, light * (0.72 + a.depth / 520));
      ctx.lineWidth = 0.42 + random() * 0.92;
      ctx.beginPath();
      ctx.moveTo(a.x + dx, a.y + dy);
      ctx.lineTo(b.x + dx, b.y + dy);
      ctx.stroke();
    }
  }
  return loops.flatMap((loop) =>
    [0, 1].map(() => ({
      ...loop,
      offset: random() * turn,
      speed: 0.35 + random() * 0.44,
    })),
  );
}

function surface(canvas: HTMLCanvasElement | null) {
  if (!window.CanvasRenderingContext2D) return;
  const ctx = canvas?.getContext('2d');
  if (!ctx) return;
  ctx.setTransform(2, 0, 0, 2, 0, 0);
  ctx.clearRect(0, 0, width, height);
  ctx.lineCap = 'round';
  ctx.globalCompositeOperation = 'lighter';
  return ctx;
}

export function MagneticField() {
  const still = usePrefersReducedMotion();
  const base = useRef<HTMLCanvasElement>(null);
  const sparks = useRef<HTMLCanvasElement>(null);
  const glints = useRef<ReturnType<typeof filings>>([]);

  useEffect(() => {
    const ctx = surface(base.current);
    if (ctx) glints.current = filings(ctx);
  }, []);

  useEffect(() => {
    const layer = sparks.current;
    if (still || !layer || !glints.current.length || !window.IntersectionObserver) return;
    const ctx = surface(layer);
    if (!ctx) return;
    ctx.strokeStyle = '#ff994e';
    ctx.lineWidth = 1;
    let frame = 0;
    let last = 0;
    let start = 0;
    let end = 0;
    const draw = (now: number) => {
      if (now >= end) {
        ctx.clearRect(0, 0, width, height);
        frame = 0;
        return;
      }
      frame = requestAnimationFrame(draw);
      if (now - last < 32) return;
      last = now;
      ctx.clearRect(0, 0, width, height);
      const fade = Math.min(1, Math.max(0, now - start) / 520, (end - now) / 1050);
      for (const {angle, spread, offset, speed} of glints.current) {
        const t = offset + (speed * now) / 1000;
        const a = point(angle, t, spread);
        const b = point(angle, t + 0.024, spread);
        ctx.globalAlpha = fade * (0.34 + a.depth / 900) * (0.6 + 0.4 * Math.cos(6 * t + angle));
        ctx.beginPath();
        ctx.moveTo(a.x, a.y);
        ctx.lineTo(b.x, b.y);
        ctx.stroke();
      }
    };

    // One short pass on entry, another when the pointer returns. Sleep offscreen.
    function drift() {
      if (frame) return;
      start = performance.now();
      end = start + 4200;
      frame = requestAnimationFrame(draw);
    }
    function stop() {
      cancelAnimationFrame(frame);
      frame = 0;
      ctx?.clearRect(0, 0, width, height);
    }
    const observer = new IntersectionObserver(([entry]) => (entry.isIntersecting ? drift() : stop()));
    observer.observe(layer);
    const lead = layer.closest('.lead');
    lead?.addEventListener('pointerenter', drift);
    return () => {
      observer.disconnect();
      lead?.removeEventListener('pointerenter', drift);
      stop();
    };
  }, [still]);

  return (
    <div className="field" aria-hidden="true">
      <canvas ref={base} width={width * 2} height={height * 2} />
      <canvas ref={sparks} width={width * 2} height={height * 2} />
    </div>
  );
}
