# Iron identity

The anvil, three sparks and slab lettering are drawn as SVG paths.

- [Anvil](../../public/iron.svg)
- [Wordmark for dark backgrounds](../../public/iron-on-dark.svg)
- [Wordmark for light backgrounds](../../public/iron-on-light.svg)

The logo files use outlined letters. Keep the original aspect ratios.
The site uses Space Mono for the landing page and Geist for documentation
and code. Font licenses are in [public](../../public/).

[iron-32.svg](iron-32.svg) is a separate drawing on a 32 × 32 grid.
Export at its native size onto a transparent background for
[iron-32.png](../../public/iron-32.png). The [share card](../../public/iron-social.png)
is 1200 × 630.

[Forge.tsx](../../src/components/Forge.tsx) draws a short burst on the anvil
or on a background click. Its origin is the center of the anvil face at
17% of the wordmark width and 24% of its height. If the letter spacing or
the symbol changes, check that the sparks still start at that point.
