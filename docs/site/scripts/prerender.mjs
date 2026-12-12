// Renders every route of the built app to a static HTML file in dist/, so the
// site is complete without script and each URL is a real file on GitHub Pages.
import fs from 'node:fs/promises';
import path from 'node:path';
import {fileURLToPath, pathToFileURL} from 'node:url';

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const dist = path.join(root, 'dist');
const server = path.join(root, 'dist-server');

const template = await fs.readFile(path.join(dist, 'index.html'), 'utf8');
for (const marker of ['<!--app-head-->', '<!--app-html-->']) {
  if (!template.includes(marker)) throw new Error(`dist/index.html lost its ${marker} marker`);
}
const {paths, render} = await import(pathToFileURL(path.join(server, 'entry-server.js')).href);

for (const route of paths) {
  const {html, head} = await render(route);
  const page = template.replace('<!--app-head-->', () => head).replace('<!--app-html-->', () => html);
  const file = path.join(dist, route.endsWith('/') ? `${route}index.html` : route);
  await fs.mkdir(path.dirname(file), {recursive: true});
  await fs.writeFile(file, page);
  console.log(`prerendered ${route} (${(page.length / 1024).toFixed(0)} kB)`);
}
await fs.rm(server, {recursive: true, force: true});
