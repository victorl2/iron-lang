import {createCodeLanguage, type CodeLanguageToken} from '@astryxdesign/core/CodeBlock';

const REGISTER =
  /^(?:[re]?(?:ax|bx|cx|dx|si|di|sp|bp|ip)|[abcd][lh]|(?:si|di|sp|bp)l|r(?:[89]|1[0-5])[dwb]?|[xyz]mm\d+|k[0-7])$/;
const SIZE = /^(?:BYTE|WORD|DWORD|QWORD|XMMWORD|YMMWORD|ZMMWORD|PTR)$/;

const OPERAND =
  /(?<comment>#.*$)|(?<symbol><[^>\n]+>)|(?<number>\b(?:0x[0-9a-f]+|\d+)\b)|(?<word>\b[A-Za-z_][A-Za-z0-9_]*\b)/g;

/** objdump's Intel listing: `address:  mnemonic operands  # note`, and `label:` lines. */
function tokenize(code: string): CodeLanguageToken[] {
  const tokens: CodeLanguageToken[] = [];
  let offset = 0;
  for (const line of code.split('\n')) {
    const instruction = /^(\s*[0-9a-f]+:)(\s+)(\S+)/.exec(line);
    if (instruction) {
      const [, address, gap, mnemonic] = instruction;
      tokens.push({type: 'comment', start: offset, end: offset + address.length});
      const at = offset + address.length + gap.length;
      tokens.push({type: 'keyword', start: at, end: at + mnemonic.length});
      const rest = at + mnemonic.length - offset;
      OPERAND.lastIndex = rest;
      for (let match = OPERAND.exec(line); match; match = OPERAND.exec(line)) {
        const groups = match.groups ?? {};
        let type: string | null = null;
        if (groups.comment != null) type = 'comment';
        else if (groups.symbol != null) type = 'string';
        else if (groups.number != null) type = 'number';
        else if (SIZE.test(match[0])) type = 'type';
        else if (REGISTER.test(match[0])) type = 'constant';
        if (type) tokens.push({type, start: offset + match.index, end: offset + match.index + match[0].length});
      }
    } else if (/^\S+:\s*$/.test(line)) {
      tokens.push({type: 'function', start: offset, end: offset + line.trimEnd().length - 1});
    }
    offset += line.length + 1;
  }
  return tokens;
}

/** x86-64 assembly as objdump prints it, for the hero's Assembly tab. */
export const asm = createCodeLanguage({
  name: 'asm',
  identifiers: ['asm'],
  fileExtensions: ['asm'],
  tokenize,
});
