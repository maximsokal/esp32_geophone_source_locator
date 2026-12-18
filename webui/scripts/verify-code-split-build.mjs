import { gzipSync } from 'node:zlib';
import { readFile, readdir } from 'node:fs/promises';
import { basename, join, resolve } from 'node:path';

const root = resolve(import.meta.dirname, '..');
const dist = join(root, 'dist');
const espDist = join(root, 'esp-dist');
const manifest = JSON.parse(await readFile(join(dist, '.vite', 'manifest.json'), 'utf8'));
const entries = Object.entries(manifest);
const appEntry = entries.find(([, value]) => value.isEntry === true);
if (appEntry === undefined) throw new Error('Vite manifest has no application entry.');

function requireDynamic(sourceSuffix, label) {
  const pair = entries.find(([key]) => key.endsWith(sourceSuffix));
  if (pair === undefined) throw new Error(`${label} is missing from the Vite manifest.`);
  const [key, value] = pair;
  if (value.isDynamicEntry !== true) {
    throw new Error(`${label} must remain a dynamic entry; static import would regress the phone home screen.`);
  }
  return [key, value];
}

function forbidDynamic(sourceSuffix, label) {
  const pair = entries.find(([key]) => key.endsWith(sourceSuffix));
  if (pair !== undefined && pair[1].isDynamicEntry === true) {
    throw new Error(`${label} must be part of the core console bundle; a dynamic chunk can strand the tab on a flaky ESP HTTPS link.`);
  }
}

function embeddedSymbolBase(fileName) {
  const embeddedName = `${fileName}.gz`;
  return `_binary_${embeddedName.replace(/[^A-Za-z0-9_]/g, '_')}`;
}

const [scannerKey, scanner] = requireDynamic('src/App.tsx', 'WebXR scanner');
const [seismicKey] = requireDynamic('src/features/seismic/LiveSeismicPanel.tsx', 'Live seismic panel');
const [viewportKey, viewport] = requireDynamic('src/components/ScanPointCloudViewport.tsx', '3D result viewport');
const [ukCatalogKey] = requireDynamic('src/i18n/catalog.uk.gen.ts', 'Ukrainian catalog');
const [enLazyCatalogKey] = requireDynamic('src/i18n/catalog.en.lazy.gen.ts', 'Lazy English catalog');
const [ukLazyCatalogKey] = requireDynamic('src/i18n/catalog.uk.lazy.gen.ts', 'Lazy Ukrainian catalog');
forbidDynamic('src/features/objects/ObjectsFeature.tsx', 'Object workspace');
forbidDynamic('src/features/sensors/SensorsFeature.tsx', 'Sensor diagnostics');

/*
 * Scanner/viewport JavaScript may stay lazy, but their CSS must never be lazy.
 * On the ESP32 HTTPS path a failed secondary CSS request previously made the
 * completed 3D result impossible to render. Keep all visual CSS in the single
 * versioned app.css fetched with the initial console page.
 */
if ((scanner.css ?? []).length !== 0) {
  throw new Error(`WebXR scanner emitted lazy CSS (${scanner.css.join(', ')}); scanner CSS must live in initial app.css.`);
}
if ((viewport.css ?? []).length !== 0) {
  throw new Error(`3D result viewport emitted lazy CSS (${viewport.css.join(', ')}); result CSS must live in initial app.css.`);
}

const [entryKey, entryValue] = appEntry;
for (const dynamicKey of [scannerKey, seismicKey, viewportKey, ukCatalogKey, enLazyCatalogKey, ukLazyCatalogKey]) {
  if ((entryValue.imports ?? []).includes(dynamicKey)) {
    throw new Error(`${dynamicKey} unexpectedly appears in the static entry dependency list.`);
  }
}

const indexHtml = await readFile(join(dist, 'index.html'), 'utf8');
if (/modulepreload/i.test(indexHtml)) {
  throw new Error(
    'Initial HTML contains modulepreload links; they can create a speculative parallel TLS burst against the ESP32 HTTPS server.',
  );
}

const assetNames = (await readdir(join(dist, 'assets'))).sort();
const jsNames = assetNames.filter((name) => name.endsWith('.js'));
const cssNames = assetNames.filter((name) => name.endsWith('.css'));
if (jsNames.length < 5) throw new Error(`Expected feature-split JS output, found ${jsNames.length} JS file(s).`);
if (cssNames.length !== 1) {
  throw new Error(`Expected exactly one flash-safe initial CSS asset and no lazy CSS, found ${cssNames.length}: ${cssNames.join(', ') || '(none)'}.`);
}

const initialVendorNames = jsNames.filter((name) => name.startsWith('initial-vendor-'));
if (initialVendorNames.length !== 1) {
  throw new Error(
    `Expected exactly one initial-vendor JS request for the constrained ESP HTTPS path, found ${initialVendorNames.length}: ${initialVendorNames.join(', ') || '(none)'}.`,
  );
}

function staticDependencyKeys(startKey) {
  const dependencies = new Set();
  const visit = (key) => {
    if (dependencies.has(key)) return;
    dependencies.add(key);
    for (const imported of manifest[key]?.imports ?? []) visit(imported);
  };
  visit(startKey);
  return dependencies;
}

const initialGraph = staticDependencyKeys(entryKey);
if (initialGraph.has(ukCatalogKey) || initialGraph.has(enLazyCatalogKey) || initialGraph.has(ukLazyCatalogKey)) {
  throw new Error('Lazy i18n catalog is reachable through the initial static import graph.');
}

let totalRaw = 0;
let totalGzip = 0;
const rows = [];
for (const name of jsNames) {
  const data = await readFile(join(dist, 'assets', name));
  const gzipBytes = gzipSync(data, { level: 9, mtime: 0 }).length;
  totalRaw += data.length;
  totalGzip += gzipBytes;
  rows.push({ name, rawBytes: data.length, gzipBytes });
}

const appFile = basename(entryValue.file);
const appRow = rows.find((row) => row.name === appFile);
if (appRow === undefined) throw new Error(`Entry asset ${entryValue.file} not found in dist/assets.`);
if (appRow.rawBytes >= 250_000) {
  throw new Error(`Initial console entry is too large: ${appRow.rawBytes} bytes (target < 250000).`);
}

const initialJsFiles = new Set([...initialGraph].map((key) => basename(manifest[key].file)));
if (initialJsFiles.size > 4) {
  throw new Error(`Initial static JS request count regressed: ${initialJsFiles.size} (max 4).`);
}
let initialStaticRaw = 0;
let initialStaticGzip = 0;
for (const row of rows) {
  if (initialJsFiles.has(row.name)) {
    initialStaticRaw += row.rawBytes;
    initialStaticGzip += row.gzipBytes;
  }
}
const INITIAL_JS_RAW_BUDGET = 448_521; // >= 15% reduction from 527,672 B baseline (#66)
const INITIAL_JS_GZIP_BUDGET = 130_792; // >= 15% reduction from 153,873 B baseline (#66)
if (initialStaticRaw > INITIAL_JS_RAW_BUDGET) {
  throw new Error(`Initial static JS raw size ${initialStaticRaw} exceeds budget ${INITIAL_JS_RAW_BUDGET}.`);
}
if (initialStaticGzip > INITIAL_JS_GZIP_BUDGET) {
  throw new Error(`Initial static JS gzip size ${initialStaticGzip} exceeds budget ${INITIAL_JS_GZIP_BUDGET}.`);
}

const webCatalog = JSON.parse(await readFile(resolve(root, '../i18n/web.json'), 'utf8'));
const ukSentinel = webCatalog.entries?.['nav.objects']?.uk;
if (typeof ukSentinel !== 'string' || ukSentinel.length === 0) {
  throw new Error('Could not find the Ukrainian catalog sentinel string in i18n/web.json.');
}
for (const name of [appFile, ...initialVendorNames]) {
  const data = await readFile(join(dist, 'assets', name));
  if (data.includes(Buffer.from(ukSentinel, 'utf8'))) {
    throw new Error(`Ukrainian catalog text leaked into initial asset ${name}.`);
  }
}
const ukCatalogFile = basename(manifest[ukCatalogKey].file);
const ukCatalogData = await readFile(join(dist, 'assets', ukCatalogFile));
if (!ukCatalogData.includes(Buffer.from(ukSentinel, 'utf8'))) {
  throw new Error(`Ukrainian catalog sentinel is absent from its lazy asset ${ukCatalogFile}.`);
}

const initialCssNames = (entryValue.css ?? []).map((path) => basename(path));
if (initialCssNames.length !== 1 || !cssNames.includes(initialCssNames[0])) {
  throw new Error(`Expected exactly one initial CSS asset, got ${initialCssNames.join(', ') || '(none)'}.`);
}
const secondaryNames = jsNames.filter((name) => name !== appFile).sort();
if (secondaryNames.length === 0) {
  throw new Error('Expected secondary lazy/code-split JavaScript assets for ESP embedding.');
}

const espAssetNames = (await readdir(join(espDist, 'assets'))).sort();
const generatedChunkTable = await readFile(
  join(espDist, 'generated_webui_chunk_table.inc'),
  'utf8',
);
if (generatedChunkTable.includes('_binary_generated_webui_chunks_')) {
  throw new Error(
    'ESP chunk table still contains path-prefixed _binary_generated_webui_chunks_* symbols; ESP-IDF 5.5.4 emits basename-only symbols.',
  );
}

/*
 * Vite's dynamic preload runtime may request the original hashed initial CSS
 * name, so the initial link must use that same name. The ESP table
 * must therefore expose a zero-copy URI alias backed by the same app.css symbols.
 */
const hashedCssName = initialCssNames[0];
const embeddedPage = await readFile(join(espDist, 'index.html'), 'utf8');
if (!embeddedPage.includes('src="./assets/app.js"') || embeddedPage.includes('app.js?')) {
  throw new Error('The entry URL must match lazy imports to prevent mounting a second React root.');
}
if (!embeddedPage.includes(`href="./assets/${hashedCssName}"`)) {
  throw new Error('Placement would preload a second stylesheet over HTTPS.');
}
if (!generatedChunkTable.includes(`"/assets/${hashedCssName}"`)) {
  throw new Error(`Prepared ESP chunk table is missing the hashed initial-CSS alias /assets/${hashedCssName}.`);
}
if (!generatedChunkTable.includes('webui_css_gz_start, webui_css_gz_end')) {
  throw new Error('Hashed initial-CSS alias must reuse the embedded app.css symbols instead of duplicating flash data.');
}
if (espAssetNames.includes(`${hashedCssName}.gz`)) {
  throw new Error(`Hashed CSS ${hashedCssName}.gz was embedded twice; it must remain a zero-copy alias of app.css.gz.`);
}

for (const name of secondaryNames) {
  const gzipName = `${name}.gz`;
  if (!espAssetNames.includes(gzipName)) {
    throw new Error(`Prepared ESP asset is missing: esp-dist/assets/${gzipName}.`);
  }
  const gzipData = await readFile(join(espDist, 'assets', gzipName));
  if (gzipData.length === 0) {
    throw new Error(`Prepared ESP asset is empty: esp-dist/assets/${gzipName}.`);
  }

  const symbol = embeddedSymbolBase(name);
  const startDeclaration = `asm("${symbol}_start")`;
  const endDeclaration = `asm("${symbol}_end")`;
  if (!generatedChunkTable.includes(startDeclaration)) {
    throw new Error(`Missing ESP-IDF basename start symbol for ${gzipName}: ${symbol}_start.`);
  }
  if (!generatedChunkTable.includes(endDeclaration)) {
    throw new Error(`Missing ESP-IDF basename end symbol for ${gzipName}: ${symbol}_end.`);
  }
}

console.log('Device-console code-split JS assets:');
for (const row of rows) {
  console.log(`  ${row.name.padEnd(48)} raw=${String(row.rawBytes).padStart(8)} gzip=${String(row.gzipBytes).padStart(8)}`);
}
console.log(`Initial console entry: ${appRow.name} raw=${appRow.rawBytes} gzip=${appRow.gzipBytes}`);
console.log(`Initial static JS graph: ${initialJsFiles.size} files raw=${initialStaticRaw} gzip=${initialStaticGzip}`);
console.log(`Initial vendor requests: ${initialVendorNames.length} (${initialVendorNames.join(', ')})`);
console.log('Initial HTML modulepreload: disabled');
console.log(`Total JS: raw=${totalRaw} gzip=${totalGzip}`);
console.log(`CSS assets: ${cssNames.join(', ')} (single initial asset; hashed URI aliases app.css in flash)`);
console.log(`ESP secondary JS assets: ${secondaryNames.length} basename-symbol pairs verified`);
console.log('Core console tabs: Objects + Sensors are statically reachable from app.js');
console.log(`Dynamic scanner: ${scannerKey}`);
console.log(`Dynamic seismic: ${seismicKey}`);
console.log(`Dynamic 3D viewport: ${viewportKey}`);
console.log(`Dynamic Ukrainian catalog: ${ukCatalogKey} (${ukCatalogFile})`);
console.log(`Entry: ${entryKey}`);
