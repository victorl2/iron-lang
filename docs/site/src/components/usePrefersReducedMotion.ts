import {useSyncExternalStore} from 'react';

const still = '(prefers-reduced-motion: reduce)';
function subscribe(callback: () => void) {
  const query = window.matchMedia(still);
  query.addEventListener('change', callback);
  return () => query.removeEventListener('change', callback);
}

/** Start still in the prerendered page until the browser preference is known. */
export function usePrefersReducedMotion() {
  return useSyncExternalStore(
    subscribe,
    () => window.matchMedia(still).matches,
    () => true,
  );
}
