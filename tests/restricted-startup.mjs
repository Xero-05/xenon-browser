// Run only against a copy in a location where Windows denies creation of
// a window station. A successful browser launch here is not a passing test.
import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { once } from 'node:events';
import { randomUUID, createHash } from 'node:crypto';
import { mkdir, readFile, readdir, writeFile } from 'node:fs/promises';
import { resolve } from 'node:path';

assert.equal(process.platform, 'win32');
assert(process.argv[2], 'Pass a restricted browser directory');
const dir = resolve(process.argv[2]);
const id = randomUUID();
const profile = resolve(import.meta.dirname, '../.cache', 'startup-' + id);
await mkdir(profile);
const marker = JSON.stringify({version: 1, introductionCompleted: true, automaticUpdateChecks: false});
await writeFile(resolve(profile, 'ui-settings.json'), marker);
const sha256 = createHash('sha256').update(await readFile(resolve(dir,'Xenon.dll'))).digest('hex');
const child = spawn(resolve(dir, 'Xenon.exe'), ['--user-data-dir=' + profile, '--broker-pipe=xenon-test-' + id],
  { windowsHide: true, stdio: ['ignore','ignore','pipe'] });
let diagnostic = '';
child.stderr.setEncoding('utf8').on('data', text => { diagnostic = (diagnostic + text).slice(-2048); });
const timeout = setTimeout(() => child.kill(), 30000);
try {
  const [code] = await once(child, 'close');
  assert.equal(code, 1459, 'Expected a controlled sandbox startup refusal');
  assert.match(diagnostic, /XENON_SANDBOX_UNAVAILABLE \(5\)/);
  assert.deepEqual(await readdir(profile), ['ui-settings.json']);
  assert.equal(await readFile(resolve(profile,'ui-settings.json'),'utf8'), marker);
  console.log('PASS Restricted launch reports access denied before opening the profile. Xenon.dll SHA-256',sha256);
} finally { clearTimeout(timeout); }
