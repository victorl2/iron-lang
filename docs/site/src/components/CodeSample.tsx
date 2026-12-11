import {CodeBlock} from '@astryxdesign/core/CodeBlock';
import {iron} from '../ironLanguage';

type CodeSampleProps = {
  code: string;
  /** File name shown in the header bar. */
  title?: string;
  /** Name of the docs/examples program this is, for the example-parity check. */
  example?: string;
  language?: 'iron' | 'bash' | 'powershell' | 'plaintext';
};

export function CodeSample({code, title, example, language = 'iron'}: CodeSampleProps) {
  return (
    <CodeBlock
      code={code.replace(/\n+$/, '')}
      language={language === 'iron' ? iron : language}
      title={title}
      hasLanguageLabel={false}
      // Colours are set in the markup, so the page reads the same before and after its script runs.
      highlightMode="spans"
      width="100%"
      data-example={example}
    />
  );
}
