import {createCodeLanguage, type CodeLanguageToken} from '@astryxdesign/core/CodeBlock';

// The keywords of the lexer (src/lexer/lexer.c). The pages show the latest
// release, so scripts/check_site_release.py requires every keyword of the
// release tag here and nothing that is not a keyword on main.
// Reserved words are included so that the examples showing their rejection
// highlight them the same way.
const KEYWORDS = new Set(
  (
    'and await break comptime continue copy defer drop elif else enum extends extern false for ' +
    'free func heap if impl import in init interface is leak match mut nocopy not null object ' +
    'or parallel patch pool private pub pure readonly return self shared spawn static super ' +
    'threadsafe true try unchecked val var weak while'
  ).split(' '),
);

const TOKEN =
  /(?<comment>(?:--|\/\/)[^\n]*)|(?<string>"(?:\\.|[^"\\\n])*")|(?<number>\b\d[\d_]*(?:\.\d[\d_]*)?(?:[eE][+-]?\d+)?\b)|(?<id>\b[A-Za-z_][A-Za-z0-9_]*\b)/g;

function tokenize(code: string): CodeLanguageToken[] {
  const tokens: CodeLanguageToken[] = [];
  for (const match of code.matchAll(TOKEN)) {
    const start = match.index;
    const end = start + match[0].length;
    const groups = match.groups ?? {};
    let type: string | null = null;
    if (groups.comment != null) type = 'comment';
    else if (groups.string != null) type = 'string';
    else if (groups.number != null) type = 'number';
    else {
      const word = match[0];
      const isUpper = word[0] >= 'A' && word[0] <= 'Z';
      if (KEYWORDS.has(word)) type = 'keyword';
      else if (isUpper && word.length > 1 && word === word.toUpperCase()) type = 'constant';
      else if (isUpper) type = 'type';
      else if (code[end] === '(') type = 'function';
    }
    if (type) tokens.push({type, start, end});
  }
  return tokens;
}

/** Iron for CodeBlock and Markdown fences: ```iron. */
export const iron = createCodeLanguage({
  name: 'iron',
  identifiers: ['iron'],
  fileExtensions: ['iron'],
  tokenize,
});
