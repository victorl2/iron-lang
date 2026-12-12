import {Children, createContext, useContext, useMemo, type CSSProperties, type ReactNode} from 'react';
import {CodeBlock} from '@astryxdesign/core/CodeBlock';
import {Heading} from '@astryxdesign/core/Heading';
import {Link} from '@astryxdesign/core/Link';
import {Markdown, type MarkdownComponents} from '@astryxdesign/core/Markdown';
import {parseOutlineFromMarkdown, type OutlineItem} from '@astryxdesign/core/Outline';
import {toml} from '@astryxdesign/core/CodeBlock/languages/toml';
import {iron} from '../ironLanguage';
import {GITHUB_REPO, SITE_PAGE_BY_SOURCE} from '../site';

const CODE_LANGUAGES = [iron, toml];

/*
 * The docs label a fence `iron` only when the doc-test runner should compile
 * it. Fragments, signatures and stub lines are fenced as `text` or left
 * unlabelled; they are still Iron and are coloured as Iron. Compiler output,
 * shell sessions and grammar rules are not.
 */
const IRON_LINE =
  /^\s*(?:(?:pub|private|pure|readonly)\s+)*(?:func|val|var|object|enum|interface|import|impl|extern|if|match|for|while)\b|^\s*\/\/iron:|\)\s*->\s*[(\[]?[A-Z]/m;
const NOT_SOURCE = /(?:error|warning|note)\[E?\d*|^\s*-->|^\s*\$ |::=|^\s*(?:note|error|warning|iron):/m;

export function fenceLanguage(language: string | undefined, code: string) {
  if (language === 'iron') return iron;
  if (language === 'toml') return toml;
  if (language === 'sh') return 'bash';
  if (language === 'jsonc') return 'json';
  if ((!language || language === 'text') && IRON_LINE.test(code) && !NOT_SOURCE.test(code)) return iron;
  return language ?? 'plaintext';
}
const EXPLICIT_ID = /\s*\{#([A-Za-z0-9_-]+)\}\s*$/;

/**
 * Heading anchors by the rule scripts/check_doc_links.py checks the docs
 * against: lowercase, drop markup and punctuation, spaces to '-'. The manual's
 * own table of contents and every /docs/#… link on the site use them.
 */
function githubSlug(text: string): string {
  return text
    .trim()
    .replace(/[`*_~]/g, '')
    .toLowerCase()
    .replace(/[^\p{L}\p{N}_\- ]/gu, '')
    .replace(/ /g, '-');
}

/**
 * The document without its HTML comments. The docs carry directives for the
 * doc-test runner in comments (`<!-- doctest-imports: … -->`); they are not
 * part of the page. Fenced code is left as written.
 */
export function stripComments(markdown: string): string {
  const parts = markdown.split(/(^```[^\n]*\n[\s\S]*?^```[ \t]*$)/m);
  return parts
    .map((part, index) => (index % 2 === 1 ? part : part.replace(/<!--[\s\S]*?-->[ \t]*\n?/g, '')))
    .join('');
}

export type DocHeading = {id: string; label: string; level: number};

/**
 * The headings of a document, with the ids the page gives them, keyed by the
 * id Markdown generates. A heading ending in `{#name}` takes that id.
 */
export function parseDocHeadings(markdown: string): Map<string, DocHeading> {
  const seen = new Map<string, number>();
  const headings = new Map<string, DocHeading>();
  for (const item of parseOutlineFromMarkdown(markdown) as OutlineItem[]) {
    const raw = String(item.label);
    const explicit = raw.match(EXPLICIT_ID);
    let id: string;
    let label = raw;
    if (explicit) {
      id = explicit[1];
      label = raw.replace(EXPLICIT_ID, '');
    } else {
      const slug = githubSlug(raw);
      const count = seen.get(slug) ?? 0;
      seen.set(slug, count + 1);
      id = count ? `${slug}-${count}` : slug;
    }
    headings.set(item.id, {id, label, level: item.level ?? 2});
  }
  return headings;
}

type DocContext = {
  headings: Map<string, DocHeading>;
  /** Featured example sources, by their trimmed text, to their names. */
  examples?: Record<string, string>;
};
const Context = createContext<DocContext>({headings: new Map()});

/** Keep a heading clear of the sticky top navigation when it is the target of a link. */
const headingStyle: CSSProperties = {
  scrollMarginTop: 'calc(var(--spacing-10) * 2)',
  marginBlockStart: 'var(--spacing-6)',
};
const codeStyle: CSSProperties = {marginBlock: 'var(--spacing-2)'};

function stripExplicitId(children: ReactNode): ReactNode {
  const parts = Children.toArray(children);
  const last = parts[parts.length - 1];
  if (typeof last === 'string' && EXPLICIT_ID.test(last)) {
    const text = last.replace(EXPLICIT_ID, '');
    return text ? [...parts.slice(0, -1), text] : parts.slice(0, -1);
  }
  return children;
}

/**
 * A relative link from a docs/ file: the site page when the target is a
 * manual with one, otherwise the file or directory on GitHub.
 */
export function resolveDocLink(href: string): string {
  if (/^(?:[a-z][a-z0-9+.-]*:|\/|#)/i.test(href)) return href;
  const [target, fragment = ''] = href.split(/(?=#)/);
  const parts = ['docs'];
  for (const piece of target.split('/')) {
    if (piece === '..') parts.pop();
    else if (piece && piece !== '.') parts.push(piece);
  }
  const repoPath = parts.join('/');
  const page = repoPath.startsWith('docs/') ? SITE_PAGE_BY_SOURCE[repoPath.slice('docs/'.length)] : undefined;
  if (page) return page + fragment;
  const last = parts[parts.length - 1] ?? '';
  const kind = target.endsWith('/') || !last.includes('.') ? 'tree' : 'blob';
  return `${GITHUB_REPO}/${kind}/main/${repoPath}${fragment}`;
}

const components: Partial<MarkdownComponents> = {
  heading({level, children, id}) {
    const {headings} = useContext(Context);
    const heading = id ? headings.get(id) : undefined;
    return (
      <Heading level={level} id={heading?.id ?? id} style={headingStyle}>
        {stripExplicitId(children)}
      </Heading>
    );
  },
  link({href, children}) {
    return <Link href={resolveDocLink(href)}>{children}</Link>;
  },
  code({code, language}) {
    const {examples} = useContext(Context);
    const example = language === 'iron' ? examples?.[code.trim()] : undefined;
    return (
      <CodeBlock
        code={code}
        language={fenceLanguage(language, code)}
        width="100%"
        hasLanguageLabel={false}
        highlightMode="spans"
        data-example={example}
        style={codeStyle}
      />
    );
  },
};

type DocMarkdownProps = {
  children: string;
  headings?: Map<string, DocHeading>;
  examples?: Record<string, string>;
};

/** A docs/ Markdown file as Astryx components, with the site's anchors, links and Iron highlighting. */
export function DocMarkdown({children, headings, examples}: DocMarkdownProps) {
  const context = useMemo(
    () => ({headings: headings ?? parseDocHeadings(children), examples}),
    [children, headings, examples],
  );
  return (
    <Context.Provider value={context}>
      <Markdown components={components} codeLanguages={CODE_LANGUAGES} contentWidth="100%">
        {children}
      </Markdown>
    </Context.Provider>
  );
}
