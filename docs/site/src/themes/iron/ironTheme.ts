import {defineTheme} from '@astryxdesign/core/theme';
import {themePalette} from '@astryxdesign/core/palette';
import {neutralTheme} from '@astryxdesign/theme-neutral';

/** ironlang.dev is drawn in one mode: the dark page the site has always had. */
export const colorModes = ['dark'];

// A machine shop at night: warm graphite surfaces, bone-coloured text, and
// one hot-metal orange. The light halves repeat the dark ones because the
// theme only ever draws dark.
const BODY = '#161513';
const CARD = '#1c1a18';
const RAISED = '#262421';
const DEEP = '#12110f';
const TEXT = '#efe9de';
const SECONDARY = '#aaa398';
const IRON = '#e8590c';

const both = (value: string): [string, string] => [value, value];

export const ironTheme = defineTheme({
  name: 'iron',
  extends: neutralTheme,
  palette: themePalette({accent: IRON, neutral: '#8a847a', recipe: 'astryx-oklch-v2'}),
  typography: {
    scale: {base: 16, ratio: 1.2},
    body: {
      family: 'Geist',
      fallbacks: "-apple-system, BlinkMacSystemFont, 'Segoe UI', sans-serif",
    },
    code: {
      family: 'Geist Mono',
      fallbacks: "ui-monospace, 'SF Mono', Menlo, Consolas, monospace",
    },
  },
  radius: {base: 8, multiplier: 1},
  tokens: {
    '--color-background-body': both(BODY),
    '--color-background-card': both(CARD),
    '--color-background-muted': both(CARD),
    '--color-background-surface': both(RAISED),
    '--color-background-popover': both(RAISED),
    '--color-syntax-background': both(DEEP),
    '--color-text-primary': both(TEXT),
    '--color-text-secondary': both(SECONDARY),
    '--color-icon-primary': both(TEXT),
    '--color-icon-secondary': both(SECONDARY),
    '--color-border': both('#efe9de14'),
    '--color-accent': both(IRON),
    // The tint behind a highlighted code line: the accent at low strength, so the code stays readable.
    '--color-accent-muted': both(`${IRON}1f`),
    '--color-on-accent': both(BODY),
    '--text-heading-1-weight': 'var(--font-weight-medium)',
    '--text-heading-2-weight': 'var(--font-weight-medium)',
    '--text-heading-3-weight': 'var(--font-weight-medium)',
    '--text-heading-4-weight': 'var(--font-weight-medium)',
  },
});
