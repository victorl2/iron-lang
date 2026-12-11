import {DocPage} from '../components/DocPage';
import type {GuidePage as Guide} from '../site';

const exampleSources = import.meta.glob<string>('@repo/docs/examples/*.iron', {
  eager: true,
  query: '?raw',
  import: 'default',
});

/** Featured examples, by their text, so a manual block that shows one is marked as that example. */
const EXAMPLES: Record<string, string> = Object.fromEntries(
  Object.entries(exampleSources).map(([file, source]) => [
    source.trim(),
    file.replace(/^.*\//, '').replace(/\.iron$/, ''),
  ]),
);

export function GuidePage({guide, markdown}: {guide: Guide; markdown: string}) {
  return <DocPage current={`/${guide.path}/`} markdown={markdown} examples={EXAMPLES} />;
}
