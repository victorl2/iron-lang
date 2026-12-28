import {useEffect, useRef} from 'react';
import {usePrefersReducedMotion} from './usePrefersReducedMotion';

const lifetime = 950;
const ignore = 'a, button, input, select, textarea, summary, label, pre, code, [contenteditable], [role="tab"]';

function strike(x: number, y: number) {
  // Hot filings cool quickly. Faster fragments leave longer trails.
  const sparks = Array.from({length: 18}, () => {
    const angle = Math.random() * Math.PI * 1.22 - 0.11 * Math.PI;
    const speed = 65 + Math.random() * 370;
    return {
      dx: Math.cos(angle) * speed,
      dy: -Math.sin(angle) * speed,
      life: 220 + Math.random() * 510,
      width: 0.6 + Math.random() * 1.45,
    };
  });
  return {x, y, sparks, born: performance.now()};
}

function paint(ctx: CanvasRenderingContext2D, hit: ReturnType<typeof strike>, elapsed: number) {
  const t = elapsed / lifetime;
  const radius = Math.hypot(ctx.canvas.width, ctx.canvas.height) * (1 - (1 - t) ** 2);
  ctx.save();
  ctx.translate(hit.x, hit.y);

  // A broad pulse of heat crosses the page behind the type.
  const heat = ctx.createRadialGradient(0, 0, 0, 0, 0, radius + 90);
  heat.addColorStop(0, 'rgba(255,109,38,.08)');
  heat.addColorStop(0.48, 'rgba(255,91,23,.045)');
  heat.addColorStop(0.72, 'rgba(247,82,12,.14)');
  heat.addColorStop(1, 'rgba(223,53,0,0)');
  ctx.globalAlpha = (1 - t) ** 2;
  ctx.fillStyle = heat;
  ctx.fillRect(-hit.x, -hit.y, ctx.canvas.width, ctx.canvas.height);

  const seconds = elapsed / 1000;
  for (const spark of hit.sparks) {
    const age = elapsed / spark.life;
    if (age >= 1) continue;
    const x = spark.dx * seconds;
    const y = spark.dy * seconds + 420 * seconds ** 2;
    const trail = 0.025 * (1 - age);
    ctx.beginPath();
    ctx.moveTo(x, y);
    ctx.lineTo(x - spark.dx * trail, y - (spark.dy + 840 * seconds) * trail);
    ctx.globalAlpha = 1 - age;
    ctx.lineWidth = spark.width;
    ctx.strokeStyle = age < 0.12 ? '#fff2c6' : age < 0.34 ? '#ffae51' : '#ff5d15';
    ctx.stroke();
  }
  ctx.restore();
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
    let hits: ReturnType<typeof strike>[] = [];

    const draw = (now: number) => {
      ctx.clearRect(0, 0, canvas.width, canvas.height);
      hits = hits.filter((hit) => now - hit.born < lifetime);
      for (const hit of hits) paint(ctx, hit, Math.max(0, now - hit.born));
      frame = hits.length ? requestAnimationFrame(draw) : 0;
      if (!frame) canvas.width = canvas.height = 0;
    };

    const onClick = (event: MouseEvent) => {
      const target = event.target;
      if (event.defaultPrevented || event.button || !(target instanceof Element)) return;
      const anvil = button.contains(target);
      if (!anvil && (!event.detail || target.closest(ignore) || !window.getSelection()?.isCollapsed)) return;
      if (canvas.width !== window.innerWidth || canvas.height !== window.innerHeight) {
        canvas.width = window.innerWidth;
        canvas.height = window.innerHeight;
      }

      const box = button.getBoundingClientRect();
      const faceX = box.left + box.width * 0.17;
      const faceY = box.top + box.height * 0.24;
      const hit = anvil ? strike(faceX, faceY) : strike(event.clientX, event.clientY);
      hits = [...hits.slice(-2), hit];
      if (!frame) frame = requestAnimationFrame(draw);
      if (box.bottom > 0 && box.top < canvas.height) {
        const distance = Math.hypot(faceX - hit.x, faceY - hit.y);
        glow?.cancel();
        glow = button.animate(
          [
            {filter: 'brightness(1)'},
            {filter: 'brightness(1.46) drop-shadow(0 0 13px #ff671b66)', offset: 0.18},
            {filter: 'brightness(1)'},
          ],
          {duration: 470, delay: Math.min(380, distance * 0.28)},
        );
      }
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
