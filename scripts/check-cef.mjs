// Advisory only. A new CEF version requires a complete distribution and a patch review.
import { readFile } from 'node:fs/promises';

function versionParts(version) {
  const match = /^(\d+)\.(\d+)\.(\d+)\+g[a-f0-9]+\+chromium-(\d+)\.(\d+)\.(\d+)\.(\d+)$/u.exec(version);
  return match && [...match.slice(4), ...match.slice(1, 4)].map(Number);
}

function compare(a, b) {
  for (let i = 0; i < a.length; i++) if (a[i] !== b[i]) return a[i] - b[i];
  return 0;
}

export function compareCef(pinned, index) {
  const current = versionParts(pinned);
  if (!current) throw new Error('Unrecognized pinned CEF version.');
  let latest;
  for (const build of index.windows64.versions) {
    if (build.channel !== 'stable') continue;
    const parts = versionParts(build.cef_version);
    if (!parts) continue; // Legacy CEF version scheme.
    const base = 'cef_binary_' + build.cef_version + '_windows64_minimal.tar.';
    const file = build.files.find(f => f.type === 'minimal' && (f.name === base + 'xz' || f.name === base + 'bz2'));
    if (file && (!latest || compare(parts, latest.parts) > 0)) latest = { version: build.cef_version, archive: file.name, parts };
  }
  if (!latest) throw new Error('No stable Windows x64 minimal CEF distribution found.');
  const diff = compare(latest.parts, current);
  return { pinned, stable: latest.version, archive: latest.archive,
    status: diff > 0 ? 'update available' : pinned === latest.version ? 'current' : 'review index and pin' };
}

if (import.meta.main) {
  const { cef } = JSON.parse(await readFile(new URL('../dependencies.lock.json', import.meta.url), 'utf8'));
  const response = await fetch('https://cef-builds.spotifycdn.com/index.json', {
    redirect: 'error', signal: AbortSignal.timeout(30_000),
  });
  if (!response.ok) throw new Error('CEF build index HTTP ' + response.status);
  const report = compareCef(cef.version, await response.json());
  console.log(JSON.stringify(report, null, 2));
  if (report.status !== 'current') {
    console.error('Review the stable distribution and both Xenon recipes. See docs/BUILD.md.');
    process.exitCode = 1;
  }
}
