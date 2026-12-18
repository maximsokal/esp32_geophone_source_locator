/*
 * The page must load the application entry under ONE URL. index.html is rewritten to ./assets/app.js?v=<build>, but a lazy
 * chunk that imports a shared export from the entry asks for ./assets/app.js. A browser treats the two URLs as two
 * modules, so app.js is downloaded and run a second time: a second installClientDiagnostics() and a second createRoot()
 * on #root. Board log 2026-12-17: one GET / (index is no-store), app.js?v=... at 33.2 s, plain app.js at 41.6 s, and two
 * page instances (1af77196, 63174bf1) booted 7.5 s apart and sent heartbeats side by side for the next ten minutes.
 */
import assert from 'node:assert/strict';
import { fileURLToPath } from 'node:url';
import { cp, rm, mkdir, mkdtemp, readFile, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join, posix } from 'node:path';
import { execFile } from 'node:child_process';
import { promisify } from 'node:util';
import { gunzipSync } from 'node:zlib';
import { test } from 'node:test';

const run = promisify(execFile);
const here = fileURLToPath(new URL('.', import.meta.url));

async function fakeBuild(t) {
  const root = await mkdtemp(join(tmpdir(), 'esp-assets-'));
  t.after(() => rm(root, {recursive:true, force:true}));
  await mkdir(join(root, 'scripts'), { recursive: true });
  await cp(join(here, 'prepare-esp-assets.mjs'), join(root, 'scripts', 'prepare-esp-assets.mjs'));
  const dist = join(root, 'dist');
  await mkdir(join(dist, '.vite'), { recursive: true });
  await mkdir(join(dist, 'assets'), { recursive: true });
  await writeFile(join(dist, '.vite', 'manifest.json'), JSON.stringify({
    'index.html': { file: 'assets/app.js', isEntry: true, css: ['assets/index-abc.css'] },
  }));
  await writeFile(join(dist, 'index.html'),
    '<!doctype html><html><head><script type="module" crossorigin src="./assets/app.js"></script>' +
    '<link rel="stylesheet" crossorigin href="./assets/index-abc.css"></head><body><div id="root"></div></body></html>');
  await writeFile(join(dist, 'assets', 'app.js'), 'export const shared=1;import("./sourceHighlight-x.js");');
  await writeFile(join(dist, 'assets', 'index-abc.css'), 'body{}');
  /* What rolldown emits for a lazy chunk that uses a module living in the entry chunk. */
  await writeFile(join(dist, 'assets', 'sourceHighlight-x.js'), 'import{shared as a}from"./app.js";export default a;');
  await run(process.execPath, [join(root, 'scripts', 'prepare-esp-assets.mjs')]);
  return join(root, 'esp-dist');
}

function entryUrlsFromChunk(source) {
  return [...source.matchAll(/(?:from\s*|import\s*\(?\s*)["'](\.\/app\.js[^"']*)["']/g)]
    .map((match) => posix.join('/assets', match[1]));
}

test('the entry module is requested under a single URL', async t => {
  const esp = await fakeBuild(t);
  const index = await readFile(join(esp, 'index.html'), 'utf8');
  const script = index.match(/<script[^>]*src="([^"]+)"/)[1];
  const fromIndex = posix.join('/', script);
  const chunk = gunzipSync(await readFile(join(esp, 'assets', 'sourceHighlight-x.js.gz'))).toString('utf8');
  const fromChunk = entryUrlsFromChunk(chunk);
  assert.ok(fromChunk.length > 0, 'fake chunk must import the entry');
  for (const url of fromChunk) assert.equal(url, fromIndex, `chunk loads ${url}, index loads ${fromIndex}`);
});
