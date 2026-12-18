import assert from 'node:assert/strict';
import { readFile, readdir } from 'node:fs/promises';
import { gunzipSync } from 'node:zlib';
import { chromium } from 'playwright';

// Serve the actual ESP asset set. No device or API session is needed.
const html = await readFile('esp-dist/index.html', 'utf8');
const assets = new Map();
for (const file of await readdir('esp-dist/assets')) {
  if (!file.endsWith('.gz')) continue;
  assets.set('/assets/' + file.slice(0,-3), gunzipSync(await readFile('esp-dist/assets/' + file)));
}
const browser = await chromium.launch();
try {
  const page = await browser.newPage();
  const requests = [];
  await page.addInitScript(() => {
    const roots = new Set();
    window.__REACT_DEVTOOLS_GLOBAL_HOOK__ = {
      supportsFiber: true, inject: () => 1,
      onCommitFiberRoot: (_, root) => {
        if (root.containerInfo?.id === 'root') roots.add(root);
        window.rootCount = roots.size;
      },
      onCommitFiberUnmount() {},
    };
  });
  await page.route('**/*', route => {
    const url = new URL(route.request().url());
    if (url.pathname === '/') return route.fulfill({body:html,contentType:'text/html'});
    if (url.pathname === '/assets/app.js') requests.push(url.pathname + url.search);
    const css = url.pathname.endsWith('.css');
    const body = assets.get(css ? '/assets/app.css' : url.pathname);
    return body ? route.fulfill({body,contentType:css?'text/css':'application/javascript',headers:{'Cache-Control':'no-store'}})
      : route.fulfill({status:503,json:{ok:false}});
  });
  await page.goto('https://esp.test/');
  await page.waitForFunction(() => window.rootCount > 0, null, {timeout:5000});
  const lazy = [...assets.keys()].filter(path => path.endsWith('.js') && path !== '/assets/app.js' &&
    assets.get(path).includes('./app.js'));
  assert.ok(lazy.length, 'exercise an actual import back to the entry');
  await page.evaluate(async paths => {
    for (const path of paths) await import(path);
    await new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve)));
  }, lazy);
  const roots = await page.evaluate(() => window.rootCount);
  console.log({requests,roots,lazy:lazy.length});
  assert.equal(roots,1);
  assert.deepEqual(requests,['/assets/app.js']);
} finally {
  await browser.close();
}
