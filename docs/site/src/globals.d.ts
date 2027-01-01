/** The release the site advertises, set by vite.config.ts. */
declare const __IRON_VERSION__: string;
declare const __IRON_HAS_GUIDE__: boolean;
declare const __IRON_MEDIANS__: ReturnType<typeof import('../scripts/benchmarks.mjs').benchmarkMedians>;
