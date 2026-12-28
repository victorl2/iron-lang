// Renders every route of the built app to a static HTML file in dist/, so the
// site is complete without script and each URL is a real file on GitHub Pages.
import fs from 'node:fs/promises';
import path from 'node:path';
import {fileURLToPath, pathToFileURL} from 'node:url';
import {JSDOM} from 'jsdom';
import {benchmarkData, sectionErrors} from './benchmarks.mjs';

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

// The first view of the benchmarks says what the receipts say. The others are
// checked with the page's script by hydration_check.mjs.
const {runs} = benchmarkData(path.join(root, '../../bench/site/export.py'));
const home = new JSDOM(await fs.readFile(path.join(dist, 'index.html'), 'utf8')).window.document;
const section = home.querySelector('#benchmarks');
const first = runs.find((run) => run.id === section?.querySelector('select[aria-label="Workload"] option[selected]')?.getAttribute('value'));
const problems = section && first ? sectionErrors(section, first) : ['the front page has no benchmark section with a chosen workload'];

// The site compares Iron with its references and names no other language's project.
const kept = /blood/i;
for (const name of await fs.readdir(dist, {recursive: true})) {
  const file = path.join(dist, name);
  if (kept.test(name)) problems.push(`${name}: a name that is kept off the site`);
  if (!/\.(html|js|css|json|txt|md|svg|xml|map|webmanifest|csv|sh|ps1)$/.test(name) || !(await fs.stat(file)).isFile()) continue;
  const found = kept.exec(await fs.readFile(file, 'utf8'));
  if (found) problems.push(`${name}: holds "${found[0]}", which is kept off the site`);
}
if (problems.length > 0) throw new Error('the built site is wrong:\n' + problems.join('\n'));
