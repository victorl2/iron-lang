const paths = {
  copy: 'M8 8h12v13H8zM4 16H3V3h12v1',
  prompt: 'M8 6l6 6-6 6',
  down: 'M12 3v17m-7-7 7 7 7-7',
  external: 'M5 19 19 5M6 5h13v13',
  check: 'm4 12 5 5L20 6',
  pause: 'M8 5v14M16 5v14',
  play: 'M6 4v16l13-8Z',
  close: 'M5 5l14 14M5 19 19 5',
};

export function Icon({name}: {name: keyof typeof paths}) {
  return (
    <svg
      width="18"
      height="18"
      viewBox="0 0 24 24"
      fill="none"
      stroke="currentColor"
      strokeWidth={name === 'pause' ? 3 : 1.8}
      strokeLinecap="round"
      strokeLinejoin="round"
      aria-hidden="true">
      <path d={paths[name]} />
    </svg>
  );
}
