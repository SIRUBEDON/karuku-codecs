// Writes the two matching-source ZIPs (codecs/kururi-codec-sources.zip and codecs/kururi-avif-sources.zip).
//   node scripts/codecs/package-sources.mjs BUILD_DIRECTORY [--out DIR]
//        the upstream sources archived from BUILD_DIRECTORY/sources (git archive at the locked commits, the locked
//        tarballs), plus this tree's codec/build code, src/media, notices and licenses.
//   node scripts/codecs/package-sources.mjs --reuse-upstream [--out DIR]
//        without the upstream checkouts: every upstream/* entry is taken from the committed ZIPs in codecs/ (bytes
//        unchanged, stored) after checking the set against sources.lock.json (each locked commit and archive under
//        its name, in its ZIP, nothing else; an archive's sha256 must match), and everything else is rebuilt from
//        this tree exactly as above.
// --out DIR writes the ZIPs there instead of codecs/. The output is reproducible: the same inputs give the same bytes
// (sorted directory listings, a fixed entry time).
import { spawnSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { mkdir, readFile, writeFile, readdir } from 'node:fs/promises';
import { resolve, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { zipSync, unzipSync } from 'fflate';

const root = fileURLToPath(new URL('../../', import.meta.url));
const LIMIT = 25 * 1024 * 1024;
// The DOS time fflate writes is read from local-time fields, so a date built from local fields is the same everywhere.
const MTIME = new Date(1980, 0, 1, 0, 0, 0);
const ZIPS = { codec: 'kururi-codec-sources.zip', avif: 'kururi-avif-sources.zip' };
const AVIF_SOURCES = ['aom', 'libavif'];

const args = process.argv.slice(2), reuse = args.includes('--reuse-upstream');
const outAt = args.indexOf('--out'), out = outAt >= 0 ? resolve(args[outAt + 1] ?? '') : join(root, 'codecs');
if (outAt >= 0 && !args[outAt + 1]) throw new Error('--out needs a directory');
const positional = args.filter((arg, i) => !arg.startsWith('--') && (outAt < 0 || i !== outAt + 1));
if (!reuse && !positional[0]) throw new Error('Usage: package-sources.mjs BUILD_DIRECTORY [--out DIR] | --reuse-upstream [--out DIR]');
const lock = JSON.parse(await readFile(new URL('./sources.lock.json', import.meta.url)));
const entries = {}, avifEntries = {};
const sha256 = bytes => createHash('sha256').update(bytes).digest('hex');
/** The upstream entries the lock asks for: [ZIP key ('codec' | 'avif'), entry name, archive (for its sha256) or null], in packing order. */
const wanted = [
  ...Object.entries(lock.git).map(([name, git]) => [AVIF_SOURCES.includes(name) ? 'avif' : 'codec', `upstream/${name}-${git.commit}.tar.gz`, null]),
  ...lock.archives.map(archive => ['codec', `upstream/${archive.file}`, archive]),
];

if (reuse) {
  // Only the upstream entries are read from the committed ZIPs.
  const old = {};
  for (const [key, name] of Object.entries(ZIPS))
    old[key] = unzipSync(new Uint8Array(await readFile(join(root, 'codecs', name))), { filter: file => file.name.startsWith('upstream/') });
  for (const [key, name, archive] of wanted) {
    const bytes = old[key][name];
    if (!bytes) throw new Error(`${ZIPS[key]} has no ${name} (sources.lock.json asks for it)`);
    if (archive && sha256(bytes) !== archive.sha256) throw new Error(`${ZIPS[key]}: ${name} does not match the sha256 in sources.lock.json`);
    (key === 'avif' ? avifEntries : entries)[name] = [bytes, { level: 0 }];
  }
  for (const [key, files] of Object.entries(old)) for (const name of Object.keys(files))
    if (!wanted.some(([at, want]) => at === key && want === name)) throw new Error(`${ZIPS[key]} has ${name}, which sources.lock.json does not name`);
} else {
  const work = resolve(positional[0]);
  await mkdir(join(work, 'source-archives'), { recursive: true });
  for (const [name, git] of Object.entries(lock.git)) {
    const dir = join(work, 'sources', name), file = join(work, 'source-archives', `${name}-${git.commit}.tar.gz`);
    const result = spawnSync('git', ['archive', '--format=tar.gz', `--output=${file}`, git.commit], { cwd: dir, windowsHide: true, stdio: 'inherit' });
    if (result.error || result.status) throw result.error || new Error(`Cannot archive ${name}`);
    const destination = AVIF_SOURCES.includes(name) ? avifEntries : entries;
    destination[`upstream/${name}-${git.commit}.tar.gz`] = [new Uint8Array(await readFile(file)), { level: 0 }];
  }
  for (const archive of lock.archives) entries[`upstream/${archive.file}`] = [new Uint8Array(await readFile(join(work, 'sources', archive.file))), { level: 0 }];
}

async function addTree(path) {
  const list = (await readdir(join(root, path), { withFileTypes: true })).sort((a, b) => a.name < b.name ? -1 : a.name > b.name ? 1 : 0);
  for (const file of list) {
    const relative = `${path}/${file.name}`;
    if (file.isDirectory()) await addTree(relative);
    else entries[relative] = new Uint8Array(await readFile(join(root, relative)));
  }
}
await addTree('scripts/codecs'); await addTree('src/media'); await addTree('codecs/licenses');
for (const file of ['codecs/manifest.json', 'package.json', 'package-lock.json', 'THIRD_PARTY_NOTICES.md', 'scripts/prepare-codecs.mjs'])
  entries[file] = new Uint8Array(await readFile(join(root, file)));
const readme = 'Matching sources for the dedicated kururi WASM cores.\nDownload BOTH kururi-codec-sources.zip and kururi-avif-sources.zip from /codecs/.\nThe first contains app codec/build code, notices and FFmpeg/LAME/Ogg/Vorbis/WebP/deflate sources; the second contains libavif/libaom sources.\nThey are separate so every static asset remains below the Cloudflare Workers 25 MiB limit.\nExtract upstream tar.gz and tar.xz archives into BUILD_DIRECTORY/sources, using directory names from scripts/codecs/sources.lock.json.\nAll Git archives have no directory prefix; create the corresponding directory before extraction.\nUse the pinned Emsdk and scripts/codecs/BUILD.md to rebuild/link, including your modifications.\nNo upstream FFmpeg source modification was applied. The ffmpeg.wasm CLI bindings come from the pinned source archive.\nThird-party license texts and actual FFmpeg feature configs are included.\nThe main application source license is not yet selected.\n';
entries['README.txt'] = new TextEncoder().encode(readme);
avifEntries['README.txt'] = entries['README.txt'];
avifEntries['scripts/codecs/sources.lock.json'] = entries['scripts/codecs/sources.lock.json'];
for (const [name, bytes] of Object.entries(entries)) if (/^codecs\/licenses\/lib(avif|aom)/.test(name)) avifEntries[name] = bytes;
await mkdir(out, { recursive: true });
for (const [name, source] of [[ZIPS.codec, entries], [ZIPS.avif, avifEntries]]) {
  const zip = zipSync(source, { level: 6, mtime: MTIME });
  if (zip.length > LIMIT) throw new Error(`${name} exceeds the Workers Static Assets limit; split the source package further.`);
  await writeFile(join(out, name), zip);
  console.log(`Matching ${name}: ${zip.length} bytes, ${Object.keys(source).length} entries, ${LIMIT - zip.length} bytes under the 25 MiB limit.`);
}
