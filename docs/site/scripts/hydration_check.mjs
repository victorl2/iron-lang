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
import {sectionErrors} from './benchmarks.mjs';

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
  if (page === 'index.html') {
    try {
      await checkInstaller(document, errors);
      await checkBenchmarks(dist, document, errors);
      await checkExamples(document, errors);
    } catch (error) {
      errors.push(String(error));
    }
  }
  return {page, errors, watched};
}

async function checkInstaller(document, errors) {
  const view = document.defaultView;
  const selectTab = async name => {
    document.querySelector('[role=tab][aria-controls="setup-' + name + '"]').click();
    await new Promise(resolve => setTimeout(resolve, 0));
  };
  const command = () => document.querySelector('#install [role=tabpanel]:not([hidden]) .command:not([hidden]) code')?.textContent;
  const prompt = command();
  if (!prompt?.includes('https://ironlang.dev/install/')) errors.push('missing agent setup prompt');
  await selectTab('terminal');
  const platform = document.querySelector('#install select');
  for (const [choice, suffix] of [['windows', 'install.ps1 | iex'], ['unix', 'install.sh | sh']]) {
    platform.value = choice;
    platform.dispatchEvent(new view.Event('change', {bubbles: true}));
    await new Promise(resolve => setTimeout(resolve, 0));
    if (!command()?.endsWith('https://ironlang.dev/' + suffix)) errors.push('wrong installer for ' + choice);
  }
  await selectTab('agent');
  if (command() !== prompt) errors.push('agent setup prompt changed');
}

// Every view of the section against the data the site offers for download.
async function checkBenchmarks(dist, document, errors) {
  const section = document.querySelector('#benchmarks');
  const {runs} = JSON.parse(fs.readFileSync(path.join(dist, 'benchmarks.json'), 'utf8'));
  const settle = () => new Promise(resolve => setTimeout(resolve, 0));
  const change = async (label, value) => {
    const select = section.querySelector('select[aria-label="' + label + '"]');
    if (!select || ![...select.options].some(option => option.value === value)) return false;
    select.value = value;
    select.dispatchEvent(new document.defaultView.Event('change', {bubbles: true}));
    await settle();
    return true;
  };
  const seen = new Set();
  for (const button of section.querySelectorAll('.workloads button')) {
    button.click();
    await settle();
    if (button.getAttribute('aria-pressed') !== 'true') errors.push('inactive suite ' + button.textContent);
    for (const run of runs) {
      // On the machine shown now, then on the run's own.
      for (const same of runs) if (same.workload === run.workload) await change('Workload', same.id);
      await change('Machine', run.id);
      if (section.querySelector('select[aria-label="Workload"]').value !== run.id) continue;
      for (const row of run.rows.filter(item => !item.iron)) {
        await change('Reference implementation', row.id);
        errors.push(...sectionErrors(section, run, row.id));
      }
      seen.add(run.id);
    }
  }
  for (const run of runs) if (!seen.has(run.id)) errors.push('no way to show the run ' + run.id);
}

// Exercise the interactive examples against the programs' known results.
// Wait for the React event updates between clicks, without playing a timer.
async function checkExamples(document, errors) {
  const click = async (selector, label) => {
    const button = [...document.querySelectorAll(selector)].find(item => item.textContent.trim() === label);
    if (!button) throw new Error(`missing control ${label} in ${selector}`);
    button.click();
    await new Promise(resolve => setTimeout(resolve, 0));
  };
  for (const stride of [1, 2, 3, 4]) {
    await click('.stride button', String(stride));
    for (let i = 0; i < 8; i++) await click('.trace-controls button', 'Step');
    const output = document.querySelector('.trace-output').textContent;
    const billets = [...document.querySelectorAll('.billet[data-stamped=true] text')].map(billet => billet.textContent);
    const expected = [];
    for (let billet = stride; billet <= 8; billet += stride) expected.push(String(billet));
    if (billets.join() !== expected.join() || output !== expected.map(billet => `Stamp ${billet}`).join('\n')) {
      errors.push(`billets and output must agree for stride ${stride}`);
    }
  }
  await click('.trace-controls button', 'Reset');
  if (document.querySelector('.trace-output').textContent) errors.push('reset did not clear press output');

  // Use the native setter so React sees the same change as a browser
  // dragging the slider. Check both the trace and the matching source line.
  const view = document.defaultView;
  const setValue = Object.getOwnPropertyDescriptor(view.HTMLInputElement.prototype, 'value').set;
  for (const [id, at, caption, source] of [
    ['memory', 5, 'deferred free', 'defer free big'],
    ['concurrency', 11, '143 multiples', 'guard.set'],
    ['comptime', 39, '102334155', 'table[i + 2]'],
    ['collections', 5, 'iron', 'counts.put'],
    ['failure', '25o', 'BadQuantity', 'OrderError.BadQuantity'],
    ['networking', 'GET /', '404', 'json_response(404'],
  ]) {
    const panel = document.getElementById('feature-' + id);
    const findLine = () => [...panel.querySelectorAll('pre[data-language=iron] [data-line]')]
      .find(line => line.textContent.includes(source));
    // A visible program may already highlight its first line. Blank lines
    // are always unmarked, including in the compile-time example.
    const plain = [...panel.querySelectorAll('pre[data-language=iron] [data-line]')]
      .find(line => !line.textContent.replace(/\u200b/g, '').trim())?.className;
    document.querySelector('[role=tab][aria-controls="example-' + id + '"]')?.click();
    await new Promise(resolve => setTimeout(resolve, 0));
    const input = panel.querySelector('input[type=range]');
    if (input) {
      setValue.call(input, String(at));
      input.dispatchEvent(new view.Event('input', {bubbles: true}));
      await new Promise(resolve => setTimeout(resolve, 0));
    } else {
      await click('#feature-' + id + ' .trace button', at);
    }
    if (!panel.querySelector('.trace output').textContent.includes(caption)) {
      errors.push('unexpected result for ' + id);
    }
    const marked = findLine();
    if (!plain || !marked || marked.className === plain) {
      errors.push('the ' + id + ' trace should highlight ' + source);
    }
  }

  for (const weights of [['4', '5'], ['3', '4', '2']]) {
    for (const weight of weights) await click('.weights button', weight);
    if (document.querySelector('.subsets [aria-current=true]')?.textContent !== '9') {
      errors.push(`incorrect subset sum for ${weights.join(' + ')}`);
    }
    for (const weight of weights) await click('.weights button', weight);
  }
  const matches = [...document.querySelectorAll('.subsets li button[data-match=true]')];
  if (matches.length !== 2) errors.push('exactly two subsets should sum to 9');
  for (const match of matches) {
    match.click();
    await new Promise(resolve => setTimeout(resolve, 0));
    const picked = [...document.querySelectorAll('.weights [aria-pressed=true]')].map(button => Number(button.textContent));
    if (picked.reduce((a, b) => a + b, 0) !== 9 || match.getAttribute('aria-current') !== 'true') {
      errors.push('picking 9 in the table should reveal the corresponding weights');
    }
  }
  await click('.build-sums button', 'Build table');
  if (document.querySelectorAll('.subsets li button:enabled').length !== 1) errors.push('expected the empty subset');
  await click('.build-sums button', 'Stop');
  if (document.querySelectorAll('.subsets li button:enabled').length !== 64) errors.push('expected all 64 subsets');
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
