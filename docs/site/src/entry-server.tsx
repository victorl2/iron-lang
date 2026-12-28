import {renderToString} from 'react-dom/server';
import {Root} from './Root';
import {routes} from './routes';
import {SITE_URL, type PageMeta} from './site';

export const paths = routes.map(route => route.path);

function escapeHtml(text: string): string {
  return text.replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;').replace(/"/g, '&quot;');
}

function headFor(meta: PageMeta): string {
  const title = escapeHtml(meta.title);
  const description = escapeHtml(meta.description);
  const url = SITE_URL + (meta.path === '/' ? '' : meta.path);
  return [
    `<title>${title}</title>`,
    `<meta name="description" content="${description}">`,
    `<meta property="og:title" content="${title}">`,
    `<meta property="og:description" content="${description}">`,
    `<meta property="og:type" content="website">`,
    `<meta property="og:url" content="${url}">`,
    `<meta property="og:image" content="${SITE_URL}/iron-social.png">`,
    `<meta property="og:image:width" content="1200">`,
    `<meta property="og:image:height" content="630">`,
    `<meta property="og:image:alt" content="Iron. A language for humans and machines alike.">`,
    `<meta name="twitter:card" content="summary_large_image">`,
    `<link rel="canonical" href="${url}">`,
  ].join('\n  ');
}

/** One route as static markup, with the head tags that describe it. */
export async function render(path: string): Promise<{html: string; head: string}> {
  const route = routes.find(candidate => candidate.path === path);
  if (!route) throw new Error(`no route for ${path}`);
  const {Component, meta} = await route.load();
  return {html: renderToString(<Root Page={Component} />), head: headFor(meta)};
}
