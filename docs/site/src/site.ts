/** Site-wide constants: navigation, links, and the pages rendered from docs/. */

export const GITHUB_REPO = 'https://github.com/victorl2/iron-lang';
export const GITHUB_DOCS = `${GITHUB_REPO}/blob/main/docs/`;
export const SITE_URL = 'https://ironlang.dev';

export const NAV_ITEMS = [
  {label: 'Docs', href: '/docs/'},
  {label: 'LSP', href: '/lsp/'},
  {label: 'Install', href: '/install/'},
] as const;

export type GuidePage = {
  /** Markdown file in docs/, the single source the page renders. */
  source: string;
  /** Site path segment: the page is served at /<path>/. */
  path: string;
  title: string;
  description: string;
  /** The plain Markdown copy scripts/build_llms.py publishes. */
  llms: string;
};

export const GUIDE_PAGES: GuidePage[] = [
  {
    source: 'language_definition.md',
    path: 'docs',
    title: 'Reference Manual',
    description:
      'The Iron reference manual: lexical rules, types, expressions, statements, declarations, memory, concurrency, compile-time evaluation, the standard library and every diagnostic code.',
    llms: '/llms/reference.md',
  },
  {
    source: 'networking.md',
    path: 'networking',
    title: 'Networking',
    description:
      'TCP, UDP, DNS, HTTP and HTTPS clients and servers, REST, webpages, WebSocket and WSS, and binary-safe files in Iron, with the ownership and limits that keep them safe.',
    llms: '/llms/networking.md',
  },
  {
    source: 'crypto.md',
    path: 'crypto',
    title: 'Cryptography',
    description:
      "Hashing, HMAC and request signing, HKDF, PBKDF2, scrypt, password hashing, secure random numbers, AES-256-GCM and ChaCha20-Poly1305, RSA-OAEP, hex and base64 in Iron, all on OpenSSL's libcrypto.",
    llms: '/llms/crypto.md',
  },
  {
    source: 'borrow-checking.md',
    path: 'borrow-checking',
    title: 'Borrow checking',
    description:
      "Adopting Iron's optional borrow checker: turning it on for one function or a whole package, reading its diagnostics, fixing the common reports, vouching for raw-memory code and reading --report-borrow.",
    llms: '/llms/borrow-checking.md',
  },
  {
    source: 'mysql.md',
    path: 'mysql',
    title: 'MySQL',
    description:
      "The MySQL and MariaDB client in Iron's standard library: connecting with TLS, the authentication plugins, prepared statements, typed results, transactions, connection pools and errors as values.",
    llms: '/llms/mysql.md',
  },
  {
    source: 'guide.md',
    path: 'guide',
    title: 'Projects',
    description:
      'Iron packages: iron.toml, the source layout, build, run and test, vendoring third-party code, and the project commands.',
    llms: '/llms/guide.md',
  },
  {
    source: 'json.md',
    path: 'json',
    title: 'JSON',
    description:
      "JSON in Iron's standard library: the Json value, the strict parser and its errors, the serializer, the streaming JsonWriter and JsonReader, and encoding your own types.",
    llms: '/llms/json.md',
  },
  {
    source: 'failure-convention.md',
    path: 'failure-convention',
    title: 'Failure convention',
    description:
      "How Iron's standard library reports failure: an optional for absence, Result[T, E] with an error enum for a failure the caller may tell apart, a panic for a broken invariant, and how each operation that can fail reports it.",
    llms: '/llms/failure-convention.md',
  },
  {
    source: 'simd.md',
    path: 'simd',
    title: 'SIMD',
    description:
      'Vectors in Iron: Simd[T, N] and Mask[T, N], loading and comparing lanes, counting matches, and the copies of a function the compiler builds for each CPU level.',
    llms: '/llms/simd.md',
  },
  {
    source: 'ml.md',
    path: 'ml',
    title: 'Machine learning',
    description:
      "The ml module of Iron's standard library: tensors and automatic differentiation on LibTorch, modules, optimizers, data loading, checkpoints, and installing a CPU or CUDA backend.",
    llms: '/llms/ml.md',
  },
  {
    source: 'foreign-libraries.md',
    path: 'foreign-libraries',
    title: 'Foreign libraries',
    description:
      'Binding a Windows DLL that calls back on its own threads from an Iron program: the C adapter, the extern declarations, building for Windows on Linux and running under Wine.',
    llms: '/llms/foreign-libraries.md',
  },
  {
    source: 'raylib.md',
    path: 'raylib',
    title: 'Raylib',
    description:
      'Graphics, input, audio and games in Iron with the bundled raylib binding: the frame loop, drawing, textures, text, sound and the examples.',
    llms: '/llms/raylib.md',
  },
];

/** Relative links between docs/ files resolve to the site page when one exists. */
export const SITE_PAGE_BY_SOURCE: Record<string, string> = Object.fromEntries(
  GUIDE_PAGES.map(page => [page.source, `/${page.path}/`]),
);

/** The raylib API reference: one page per category, grouped as the sidebar shows them. */
export const RAYLIB_REFERENCE_NAV = [
  {title: 'Foundation', pages: [['types', 'Types'], ['enums', 'Enums']]},
  {title: 'System', pages: [['window', 'Window & System'], ['input', 'Input'], ['file', 'Files']]},
  {
    title: '2D',
    pages: [
      ['draw2d', '2D Drawing'],
      ['coll', 'Collision'],
      ['tex', 'Textures & Images'],
      ['text', 'Text & Fonts'],
    ],
  },
  {
    title: '3D',
    pages: [
      ['draw3d', '3D Drawing'],
      ['model', 'Models & Meshes'],
      ['shader', 'Shaders'],
      ['math', 'Math'],
    ],
  },
  {title: 'Audio', pages: [['audio', 'Audio']]},
] as const;

export type PageMeta = {
  title: string;
  description: string;
  /** Canonical path, with its trailing slash or .html. */
  path: string;
};

/** The guides in the order the Docs navigation lists them. */
export const DOCS_NAV: {label: string; href: string}[] = [
  'docs',
  'guide',
  'borrow-checking',
  'failure-convention',
  'networking',
  'json',
  'crypto',
  'mysql',
  'simd',
  'ml',
  'foreign-libraries',
  'raylib',
].map(
  path => {
    const guide = GUIDE_PAGES.find(each => each.path === path);
    if (!guide) throw new Error(`no guide at /${path}/`);
    return {label: guide.title, href: `/${guide.path}/`};
  },
);
