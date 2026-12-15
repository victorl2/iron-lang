import type {ComponentType} from 'react';
import raylibReference from '../content/raylib-reference/pages.json';
import {GUIDE_PAGES, type PageMeta} from './site';

export type LoadedRoute = {Component: ComponentType; meta: PageMeta};
export type Route = {path: string; load: () => Promise<LoadedRoute>};

/** The Markdown sources in docs/, each its own chunk so a page ships only its own text. */
const guideSources = import.meta.glob<string>(
  [
    '@repo/docs/language_definition.md',
    '@repo/docs/networking.md',
    '@repo/docs/crypto.md',
    '@repo/docs/borrow-checking.md',
    '@repo/docs/mysql.md',
    '@repo/docs/guide.md',
    '@repo/docs/raylib.md',
    '@repo/docs/json.md',
    '@repo/docs/failure-convention.md',
    '@repo/docs/simd.md',
    '@repo/docs/ml.md',
    '@repo/docs/foreign-libraries.md',
  ],
  {query: '?raw', import: 'default'},
);
const raylibSources = import.meta.glob<string>('../content/raylib-reference/*.md', {
  query: '?raw',
  import: 'default',
});

function sourceLoader(sources: Record<string, () => Promise<string>>, file: string): () => Promise<string> {
  const key = Object.keys(sources).find(candidate => candidate.endsWith(`/${file}`));
  if (!key) throw new Error(`no Markdown source for ${file}`);
  return sources[key];
}

const guideRoutes: Route[] = GUIDE_PAGES.map(guide => {
  const loadMarkdown = sourceLoader(guideSources, guide.source);
  return {
    path: `/${guide.path}/`,
    async load() {
      const [{GuidePage}, markdown] = await Promise.all([import('./pages/GuidePage'), loadMarkdown()]);
      return {
        Component: () => <GuidePage guide={guide} markdown={markdown} />,
        meta: {title: `${guide.title} | Iron`, description: guide.description, path: `/${guide.path}/`},
      };
    },
  };
});

const raylibRoutes: Route[] = Object.entries(raylibReference).map(([slug, page]) => {
  const loadMarkdown = sourceLoader(raylibSources, `${slug}.md`);
  const path = `/raylib/reference/${slug}.html`;
  return {
    path,
    async load() {
      const [{RaylibReferencePage}, markdown] = await Promise.all([
        import('./pages/RaylibReferencePage'),
        loadMarkdown(),
      ]);
      return {
        Component: () => (
          <RaylibReferencePage slug={slug} title={page.title} subtitle={page.subtitle} markdown={markdown} />
        ),
        meta: {title: page.pageTitle, description: page.description, path},
      };
    },
  };
});

async function page(module: Promise<{default: ComponentType; meta: PageMeta}>): Promise<LoadedRoute> {
  const loaded = await module;
  return {Component: loaded.default, meta: loaded.meta};
}

export const routes: Route[] = [
  {path: '/', load: () => page(import('./pages/Home'))},
  {path: '/install/', load: () => page(import('./pages/Install'))},
  {path: '/lsp/', load: () => page(import('./pages/Lsp'))},
  ...guideRoutes,
  ...raylibRoutes,
];

/** The route a URL path names; /docs and /docs/index.html are /docs/. */
export function matchRoute(pathname: string): Route | undefined {
  let path = pathname.replace(/index\.html$/, '');
  if (!path.endsWith('/') && !path.endsWith('.html')) path += '/';
  return routes.find(route => route.path === path);
}
