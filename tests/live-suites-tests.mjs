// Exercise the shared release runner with synthetic bytes and stub suites only.
import test from 'node:test';
import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import { createHash } from 'node:crypto';
import { copyFile, mkdir, mkdtemp, readFile, readdir, writeFile } from 'node:fs/promises';
import { resolve, dirname } from 'node:path';
import { promisify } from 'node:util';

const source = resolve(import.meta.dirname, '..');
const run = promisify(execFile);

test('live suite runner binds the package and preserves suite failures', {
  skip: process.platform !== 'win32', timeout: 60000,
}, async () => {
  await mkdir(resolve(source, '.cache'), { recursive: true });
  const root = await mkdtemp(resolve(source, '.cache', 'runner-fixture-'));
  const at = name => resolve(root, name);
  for (const directory of ['out', 'tests', 'scripts']) await mkdir(at(directory));
  for (const path of ['tests/live-suites.ps1', 'scripts/cef-engine-provenance.ps1', 'dependencies.lock.json', 'VERSION'])
    await copyFile(resolve(source, path), at(path));
  const files = [];
  for (const path of ['Xenon.exe', 'Xenon.dll', 'libcef.dll', 'adapter/dist/src/cli.js']) {
    const data = Buffer.from('Fixture only ' + path);
    for (const location of [path.startsWith('adapter/') ? path : 'build/app/Release/' + path, 'package/' + path]) {
      await mkdir(dirname(at(location)), { recursive: true });
      await writeFile(at(location), data);
    }
    files.push({ path, sha256: createHash('sha256').update(data).digest('hex') });
  }
  const manifest = { version: (await readFile(at('VERSION'), 'utf8')).trim(), files };
  const save = () => writeFile(at('package/release-manifest.json'), JSON.stringify(manifest));
  await save();
  const env = { ...process.env };
  delete env.XENON_TEST_BUILD_DIR;
  const invoke = () => run('pwsh.exe', ['-NoProfile', '-NonInteractive', '-File', at('tests/live-suites.ps1'),
    '-PackageDirectory', at('package')], { cwd: root, windowsHide: true, env });
  for (const file of await readdir(import.meta.dirname)) {
    if (file.endsWith('.mjs')) await writeFile(at('tests/' + file), file === 'batch-integration.mjs' ? 'process.exitCode = 7;' : '');
  }
  await writeFile(at('package/adapter/dist/src/cli.js'), 'different bytes');
  await assert.rejects(invoke(), /Packaged adapter\/dist\/src\/cli.js/);
  await copyFile(at('adapter/dist/src/cli.js'), at('package/adapter/dist/src/cli.js'));
  files.push(files[1]);
  await save();
  await assert.rejects(invoke(), /Packaged Xenon.dll/);
  assert.deepEqual(await readdir(at('out')), []);
  files.pop();
  await save();
  await assert.rejects(invoke(), /Live browser suites failed.*batch-integration/);
  const [report] = await readdir(at('out'));
  const result = JSON.parse(await readFile(at('out/' + report), 'utf8'));
  assert.equal(result.mode, 'Package');
  assert.equal(result.passed, false);
  assert.equal(result.unchanged, true);
  assert.equal(result.suites.find(s => s.suite === 'batch-integration').exitCode, 7);
  assert(result.suites.some(s => s.suite === 'functional-improvements-integration' && s.exitCode === 0));
  assert(result.suites.some(s => s.suite === 'upload-entry-integration --oracle-observation' && s.exitCode === 0));
  assert(result.suites.some(s => s.suite === 'passkey-integration' && s.exitCode === 0));
});
