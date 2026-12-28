import {useEffect, useState} from 'react';

export type Platform = 'unix' | 'windows';

export const UNIX_COMMAND = "curl --proto '=https' --tlsv1.2 -sSfL https://ironlang.dev/install.sh | sh";
export const WINDOWS_COMMAND = 'irm https://ironlang.dev/install.ps1 | iex';

/** The visitor's platform once the page runs; null in the static copy and when it cannot be told. */
export function useDetectedPlatform(): {platform: Platform; name: string} | null {
  const [detected, setDetected] = useState<{platform: Platform; name: string} | null>(null);
  useEffect(() => {
    const agent = navigator.userAgent || '';
    if (/Win/.test(navigator.platform || '') || /Windows/.test(agent)) {
      setDetected({platform: 'windows', name: 'Windows'});
    } else if (/Mac/.test(navigator.platform || '') || /Macintosh/.test(agent)) {
      setDetected({platform: 'unix', name: 'macOS'});
    } else if (/Linux/.test(agent)) {
      setDetected({platform: 'unix', name: 'Linux'});
    }
  }, []);
  return detected;
}
