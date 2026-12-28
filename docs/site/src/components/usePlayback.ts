import {useEffect, useRef, useState} from 'react';

/** Pause a trace at its current step if the reader leaves the example. */
export function usePlayback(active: boolean, done: boolean) {
  const region = useRef<HTMLElement>(null);
  const [playing, setPlaying] = useState(false);
  useEffect(() => {
    if (!playing) return;
    if (done || !active || !region.current) {
      setPlaying(false);
      return;
    }
    const observer =
      window.IntersectionObserver &&
      new IntersectionObserver(
        ([entry]) => {
          if (entry.intersectionRatio < 0.01) setPlaying(false);
        },
        {threshold: 0.01},
      );
    observer?.observe(region.current);
    const onChange = () => {
      if (document.hidden) setPlaying(false);
    };
    document.addEventListener('visibilitychange', onChange);
    return () => {
      observer?.disconnect();
      document.removeEventListener('visibilitychange', onChange);
    };
  }, [active, done, playing]);
  return {region, playing, setPlaying};
}
