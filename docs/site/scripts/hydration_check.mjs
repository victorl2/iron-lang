#!/usr/bin/env node
// Every prerendered page of the built site hydrates in a DOM without an
// error, and what only the client renders is right (#1935, step 5).
//
// No browser starts where the site is built and checked, so each page of
// dist/ is loaded into jsdom with the site's own client bundle, the bundle
// is imported as the browser would run it, and the page is checked after
// React has hydrated it:
//
//   - React reports no error: a hydration mismatch (error #418 and the
//     like), an exception or a rejected promise fails the page;
//   - every link to a fragment of the same page (`#name`) names an id the
//     hydrated page has (links to other pages are checked on the HTML by
//     scripts/check_site.py);
//   - in an Iron code block, `shared`, `weak`, `threadsafe` and `readonly`,
//     outside comments and strings, carry the highlighter's keyword class.
//
// A page that only redirects (a meta refresh, no bundle) is passed over.
//
// Layout, colours and scrolling are not checked: that needs a browser.
//
// Usage: node scripts/hydration_check.mjs DIST     (run by scripts/check_site.py)

import {spawn} from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';
import {fileURLToPath, pathToFileURL} from 'node:url';

const WATCHED = ['shared', 'weak', 'threadsafe', 'readonly'];
const KEYWORD_CLASS = 'astryx-token-keyword';
const WAIT_MS = 1500;

function pages(dist) {
  const found = [];
  const walk = (dir) => {
    for (const entry of fs.readdirSync(dir, {withFileTypes: true})) {
      const full = path.join(dir, entry.name);
      if (entry.isDirectory()) walk(full);
      else if (entry.name.endsWith('.html')) found.push(path.relative(dist, full));
    }
  };
  walk(dist);
  return found.sort();
}

/** The words of a line of code that are not in a comment or a string. */
function codeWords(line) {
  const bare = line.replace(/"(?:\\.|[^"\\])*"/g, '""').replace(/(--|\/\/).*$/, '');
  return new Set(bare.match(/\b[a-z_]+\b/g) ?? []);
}

async function checkPage(dist, page) {
  const {JSDOM, VirtualConsole} = await import('jsdom');
  const html = fs.readFileSync(path.join(dist, page), 'utf8');
  const errors = [];
  const virtualConsole = new VirtualConsole();
  virtualConsole.on('error', (...args) => errors.push(`console.error: ${args.join(' ').slice(0, 400)}`));
  virtualConsole.on('jsdomError', (error) => errors.push(`jsdom: ${String(error?.message ?? error).slice(0, 400)}`));
  const url = new URL(page.replace(/(^|\/)index\.html$/, '$1'), 'https://ironlang.dev/').href;
  const dom = new JSDOM(html, {url, virtualConsole, pretendToBeVisual: true});
  const window = dom.window;
  window.matchMedia ??= () => ({
    matches: false, media: '', onchange: null,
    addListener() {}, removeListener() {}, addEventListener() {}, removeEventListener() {}, dispatchEvent() { return false; },
  });
  class Inert { observe() {} unobserve() {} disconnect() {} takeRecords() { return []; } }
  window.ResizeObserver ??= Inert;
  window.IntersectionObserver ??= Inert;
  window.scrollTo = () => {};
  // The bundle runs in this process, so the browser's globals are the window's.
  for (const name of Object.getOwnPropertyNames(window)) {
    if (name in globalThis || name.startsWith('_')) continue;
    try {
      Object.defineProperty(globalThis, name, {value: window[name], configurable: true, writable: true});
    } catch {
      // a property jsdom does not let go of: the bundle does not need it
    }
  }
  for (const name of ['window', 'self', 'document', 'navigator', 'location', 'history', 'getComputedStyle',
    'requestAnimationFrame', 'cancelAnimationFrame', 'matchMedia', 'ResizeObserver', 'IntersectionObserver',
    'Event', 'CustomEvent', 'KeyboardEvent', 'MouseEvent', 'HTMLElement', 'Element', 'Node']) {
    Object.defineProperty(globalThis, name, {value: name === 'self' ? window : window[name], configurable: true, writable: true});
  }
  // Chunks are imported from disk; the preloads the bundle asks for are not needed.
  globalThis.fetch = async () => new Response('', {status: 404});
  console.error = (...args) => errors.push(`console.error: ${args.map(String).join(' ').slice(0, 400)}`);
  process.on('uncaughtException', (error) => errors.push(`exception: ${String(error?.stack ?? error).slice(0, 400)}`));
  process.on('unhandledRejection', (error) => errors.push(`rejection: ${String(error?.stack ?? error).slice(0, 400)}`));

  const entry = html.match(/<script type="module"[^>]*\ssrc="\/([^"]+)"/);
  if (!entry && /<meta http-equiv="refresh"/i.test(html)) return {page, errors: [], redirect: true};
  if (!entry) return {page, errors: ['no module script: the page has no client bundle']};
  await import(pathToFileURL(path.join(dist, entry[1])).href);
  await new Promise((resolve) => setTimeout(resolve, WAIT_MS));

  const document = window.document;
  const root = document.getElementById('root');
  if (!root || root.childElementCount === 0) errors.push('the page is empty after hydration');
  for (const link of document.querySelectorAll('a[href^="#"]')) {
    const name = decodeURIComponent(link.getAttribute('href').slice(1));
    if (name && !document.getElementById(name)) errors.push(`a link to #${name}, which the hydrated page does not have`);
  }
  let watched = 0;
  for (const line of document.querySelectorAll('pre[data-language="iron"] [data-line]')) {
    const words = codeWords(line.textContent ?? '');
    for (const word of WATCHED) {
      if (!words.has(word)) continue;
      watched += 1;
      const marked = [...line.querySelectorAll(`.${KEYWORD_CLASS}`)].some((span) => span.textContent === word);
      if (!marked) errors.push(`\`${word}\` is not highlighted as a keyword in: ${line.textContent.trim().slice(0, 100)}`);
    }
  }
  return {page, errors, watched};
}

function runChild(script, dist, page) {
  return new Promise((resolve) => {
    const child = spawn(process.execPath, ['--no-warnings', script, '--page', dist, page], {stdio: ['ignore', 'pipe', 'pipe']});
    let out = '';
    let err = '';
    child.stdout.on('data', (chunk) => (out += chunk));
    child.stderr.on('data', (chunk) => (err += chunk));
    const timer = setTimeout(() => child.kill('SIGKILL'), 60000);
    child.on('close', (code) => {
      clearTimeout(timer);
      const last = out.trim().split('\n').pop();
      try {
        resolve(JSON.parse(last));
      } catch {
        resolve({page, errors: [`the check stopped (exit ${code}): ${(err || out).slice(-400)}`]});
      }
    });
  });
}

async function main() {
  const script = fileURLToPath(import.meta.url);
  const args = process.argv.slice(2);
  if (args[0] === '--page') {
    const result = await checkPage(path.resolve(args[1]), args[2]);
    process.stdout.write(`${JSON.stringify(result)}\n`);
    process.exit(0);
  }
  if (args.length !== 1) {
    console.error('usage: node scripts/hydration_check.mjs DIST');
    process.exit(2);
  }
  const dist = path.resolve(args[0]);
  const all = pages(dist);
  const results = [];
  const queue = [...all];
  const workers = Array.from({length: 4}, async () => {
    while (queue.length) results.push(await runChild(script, dist, queue.shift()));
  });
  await Promise.all(workers);
  const failed = results.filter((result) => result.errors.length);
  const redirects = results.filter((result) => result.redirect).length;
  const watched = results.reduce((sum, result) => sum + (result.watched ?? 0), 0);
  for (const result of failed.sort((a, b) => a.page.localeCompare(b.page))) {
    for (const error of result.errors) console.log(`- ${result.page}: ${error}`);
  }
  if (failed.length) {
    console.log(`hydration check failed: ${failed.length} of ${all.length} pages`);
    process.exit(1);
  }
  if (watched === 0) {
    console.log('hydration check failed: no code block shows shared, weak, threadsafe or readonly');
    process.exit(1);
  }
  console.log(`hydration check passed: ${all.length - redirects} pages hydrate without an error (${redirects} redirects passed over); ` +
    `${watched} uses of shared, weak, threadsafe and readonly in Iron code are highlighted`);
}

main();
