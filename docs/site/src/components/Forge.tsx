import {useEffect, useRef} from 'react';
import {usePrefersReducedMotion} from './usePrefersReducedMotion';

const lifetime = 540;
const size = 240;
const ignore = 'a, button, input, select, textarea, summary, label, pre, code, [contenteditable], [role="tab"]';

function filings(count: number) {
  return Array.from({length: count}, () => {
    const angle = Math.random() * Math.PI * 1.13 - 0.065 * Math.PI;
    const speed = 58 + Math.random() * 126;
    return {
      dx: Math.cos(angle) * speed,
      dy: -Math.sin(angle) * speed,
      life: 230 + Math.random() * 300,
      width: 0.6 + Math.random() * 0.8,
    };
  });
}

function paint(ctx: CanvasRenderingContext2D, sparks: ReturnType<typeof filings>, elapsed: number) {
  const t = elapsed / lifetime;
  const radius = 28 + 87 * (1 - (1 - t) ** 2);
  const heat = ctx.createRadialGradient(0, 0, 0, 0, 0, radius);
  heat.addColorStop(0, 'rgba(255,109,38,.052)');
  heat.addColorStop(0.62, 'rgba(247,82,12,.027)');
  heat.addColorStop(1, 'rgba(223,53,0,0)');
  ctx.globalAlpha = (1 - t) ** 2;
  ctx.fillStyle = heat;
  ctx.fillRect(-radius, -radius, radius * 2, radius * 2);

  const seconds = elapsed / 1000;
  for (const spark of sparks) {
    const age = elapsed / spark.life;
    if (age >= 1) continue;
    const x = spark.dx * seconds;
    const y = spark.dy * seconds + 155 * seconds ** 2;
    const trail = 0.026 * (1 - age);
    ctx.beginPath();
    ctx.moveTo(x, y);
    ctx.lineTo(x - spark.dx * trail, y - (spark.dy + 310 * seconds) * trail);
    ctx.globalAlpha = 0.82 * (1 - age);
    ctx.lineWidth = spark.width;
    ctx.strokeStyle = age < 0.26 ? '#ffb56e' : '#ff6b2c';
    ctx.stroke();
  }
}

export function Forge() {
  const still = usePrefersReducedMotion();
  const layer = useRef<HTMLCanvasElement>(null);
  const mark = useRef<HTMLButtonElement>(null);

  useEffect(() => {
    const canvas = layer.current;
    const button = mark.current;
    if (still || !canvas || !button || !window.CanvasRenderingContext2D) return;
    const ctx = canvas.getContext('2d');
    if (!ctx) return;
    let frame = 0;
    let glow: Animation | undefined;

    const onClick = (event: MouseEvent) => {
      const target = event.target;
      if (event.defaultPrevented || event.button || !(target instanceof Element)) return;
      const anvil = button.contains(target);
      if (!anvil && (!event.detail || target.closest(ignore) || !window.getSelection()?.isCollapsed)) return;
      let x = event.clientX,
        y = event.clientY;
      if (anvil) {
        const box = button.getBoundingClientRect();
        x = box.left + box.width * 0.17;
        y = box.top + box.height * 0.24;
        glow?.cancel();
        glow = button.animate(
          [{filter: 'brightness(1)'}, {filter: 'brightness(1.18)', offset: 0.2}, {filter: 'brightness(1)'}],
          {duration: 380},
        );
      }

      // Keep the response local even on large displays. A new tap replaces the last one.
      cancelAnimationFrame(frame);
      canvas.width = canvas.height = size;
      canvas.style.left = x - size / 2 + 'px';
      canvas.style.top = y - size / 2 + 'px';
      ctx.translate(size / 2, size / 2);
      ctx.lineCap = 'round';
      const sparks = filings(anvil ? 9 : 6);
      const start = performance.now();
      const draw = (now: number) => {
        const elapsed = Math.max(0, now - start);
        if (elapsed >= lifetime) {
          canvas.width = canvas.height = 0;
          return;
        }
        ctx.clearRect(-size / 2, -size / 2, size, size);
        paint(ctx, sparks, elapsed);
        frame = requestAnimationFrame(draw);
      };
      frame = requestAnimationFrame(draw);
    };
    window.addEventListener('click', onClick);
    return () => {
      window.removeEventListener('click', onClick);
      cancelAnimationFrame(frame);
      glow?.cancel();
      canvas.width = canvas.height = 0;
    };
  }, [still]);

  return (
    <>
      <button ref={mark} className="wordmark" disabled={still} title={still ? undefined : 'Strike the anvil'}>
        <img src="/iron-on-dark.svg" alt="Iron" width="397" height="96" />
      </button>
      <canvas ref={layer} className="pulse" aria-hidden="true" width="0" height="0" />
    </>
  );
}
