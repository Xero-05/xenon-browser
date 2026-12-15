// Opt-in production-browser benchmark. The normal startup tab occupies one of 64 slots.
import assert from 'node:assert/strict';
import { spawn, execFile } from 'node:child_process';
import { createHash, randomBytes, randomUUID } from 'node:crypto';
import { once } from 'node:events';
import { DatabaseSync } from 'node:sqlite';
import { mkdir, readFile, writeFile } from 'node:fs/promises';
import { createServer } from 'node:http';
import { connect } from 'node:net';
import { resolve } from 'node:path';
import { tmpdir } from 'node:os';
import { setTimeout as sleep } from 'node:timers/promises';
import { parseArgs, promisify } from 'node:util';
import { Client } from '@modelcontextprotocol/client';
import { memoryTrend } from './fixtures/benchmark-memory.mjs';
import { BenchmarkTransport } from './fixtures/benchmark-transport.mjs';
import { writePrivateConfig } from '../adapter/dist/src/private-config.js';

const { values } = parseArgs({ options: {
  workers: { type: 'string', default: '1' }, tabs: { type: 'string', default: '5' },
  'soak-minutes': { type: 'string', default: '0' },
  'fixture-clicks': { type: 'string', default: '0' },
  'sample-seconds': { type: 'string', default: '300' },
  'temp-profile': { type: 'boolean', default: false },
  rounds: { type: 'string', default: '5' }, journal: { type: 'string', default: '0' },
} });
function integer(name, min, max) {
  const n = Number(values[name]);
  assert(Number.isInteger(n) && n >= min && n <= max, name + ' must be between ' + min + ' and ' + max);
  return n;
}
const workers = integer('workers', 1, 16);
const tabs = integer('tabs', workers, Math.min(63, workers * 32));
const rounds = integer('rounds', 1, 100);
const journal = integer('journal', 0, 4096);
const soakMinutes = integer('soak-minutes', 0, 480);
const fixtureClicks = integer('fixture-clicks', 0, 4096);
const sampleSeconds = integer('sample-seconds', 15, 300);
assert.equal(process.platform, 'win32', 'A live Windows desktop is required');
const root = resolve(import.meta.dirname, '..');
const run = 'parallel-' + Date.now() + '-' + randomBytes(4).toString('hex');
const profile = resolve(values['temp-profile'] ? tmpdir() : resolve(root, '.cache'), run);
const config = resolve(profile, 'synthetic-client.json');
const pipeName = 'xenon-test-' + run;
const pipe = '\\\\.\\pipe\\' + pipeName;
const binary = resolve(root, 'build/app/Release/Xenon.exe');
const sha = bytes => createHash('sha256').update(bytes).digest('hex');
async function hashes() {
  const hash = async file => sha(await readFile(resolve(root, 'build/app/Release', file)));
  return { application: await hash('Xenon.dll'), engine: await hash('libcef.dll') };
}
const report = { run, workers, tabs, rounds, journal, soakMinutes, sampleSeconds, fixtureClicks, tempProfile: values['temp-profile'], memory: [], sha256: await hashes(), passed: false };
const client = new Client({ name: 'Xenon parallel benchmark', version: '1' });
const server = createServer((_req, res) => {
  res.setHeader('Content-Type', 'text/html; charset=utf-8');
  // Amplify accessibility events without sending extra broker requests.
  // Only verified agent clicks count toward throughput and journal size.
  const extra = fixtureClicks ? '<button id="pulse">Pulse</button>' : '';
  const burst = fixtureClicks ? `
    let pulses=0;
    const pulse=document.getElementById('pulse');
    pulse.onclick=()=>pulses++;
    for(let i=0;i<${fixtureClicks};i++)pulse.click();
    if(pulses!==${fixtureClicks})throw Error('Incomplete pulse sequence');
  ` : '';
  res.end('<!doctype html><button id="add">Increment</button><p id="count">Count 0</p>' + extra +
    '<script>let clicks=0; document.getElementById("add").onclick=()=>{' + burst +
    'document.getElementById("count").textContent="Count "+(++clicks)}</script>');
});
function pipeReady() {
  return new Promise(ok => {
    const socket = connect(pipe);
    socket.once('connect', () => { socket.destroy(); ok(true); });
    socket.once('error', () => { socket.destroy(); ok(false); });
  });
}
async function until(check, description = 'Synthetic fixture readiness', timeout = 30000) {
  const deadline = Date.now() + timeout;
  do {
    const result = await check();
    if (result) return result;
    await sleep(100);
  } while (Date.now() < deadline);
  throw Error(description + ' timed out');
}
async function tool(name, args) {
  const reply = await client.callTool({ name: 'xenon_' + name, arguments: args });
  if (reply.isError) throw Error(name + ' failed: ' + reply.structuredContent?.error?.code);
  return reply.structuredContent;
}
async function together(entries, fn) {
  const results = await Promise.allSettled(entries.map(fn));
  const failed = results.find(r => r.status === 'rejected');
  if (failed) throw failed.reason;
  return results.map(r => r.value);
}
function stats(samples) {
  const ordered = [...samples].sort((a,b) => a-b);
  const p = q => Number(ordered[Math.ceil(ordered.length * q)-1].toFixed(2));
  return { p50: p(0.5), p95: p(0.95), max: p(1) };
}
// Sample only this PID and its Xenon subprocesses. Sum private bytes rather
// than adding shared Chromium pages to each process's working set.
let lastRenderers, rendererGeneration = 0;
async function sampleMemory(pid, completedRounds) {
  assert(Number.isSafeInteger(pid) && pid > 0);
  const command = [
    "$ErrorActionPreference='Stop'",
    "$rows=@(Get-CimInstance Win32_Process -Filter \"Name='Xenon.exe'\" -Property ProcessId,ParentProcessId,PrivatePageCount)",
    '$ids=@(' + pid + ')',
    'do { $children=@($rows | Where-Object { $_.ParentProcessId -in $ids -and $_.ProcessId -notin $ids }); $ids+=@($children | ForEach-Object { $_.ProcessId }) } while ($children.Count)',
    '$owned=@($rows | Where-Object { $_.ProcessId -in $ids })',
    'if ($owned.Count -ne $ids.Count) { throw "Fixture process missing" }',
    // Filter renderer PIDs in WMI. Never read or log browser command lines.
    "$renderers=@(Get-CimInstance Win32_Process -Filter \"Name='Xenon.exe' AND CommandLine LIKE '%--type=renderer%'\" -Property ProcessId | ForEach-Object { $_.ProcessId })",
    '$pages=@($owned | Where-Object { $_.ProcessId -in $renderers })',
    '$browser=$owned | Where-Object { $_.ProcessId -eq $ids[0] }',
    '[pscustomobject]@{ renderers=@($pages.ProcessId | Sort-Object); privateBytes=[int64](($owned | Measure-Object PrivatePageCount -Sum).Sum); browserBytes=[int64]$browser.PrivatePageCount; rendererBytes=[int64](($pages | Measure-Object PrivatePageCount -Sum).Sum); rendererCount=$pages.Count } | ConvertTo-Json -Compress',
  ].join('; ');
  const { stdout } = await promisify(execFile)('powershell.exe', ['-NoProfile', '-NonInteractive', '-Command', command],
    { windowsHide: true, timeout: 30000 });
  const { renderers, privateBytes, browserBytes, rendererBytes, rendererCount } = JSON.parse(stdout);
  for (const n of [privateBytes, browserBytes, rendererBytes, rendererCount]) {
    assert(Number.isSafeInteger(n) && n > 0, 'Incomplete browser memory sample');
  }
  assert(browserBytes + rendererBytes <= privateBytes);
  assert.equal(renderers.length, rendererCount);
  // Detect process replacement without including any PIDs in the report.
  const identity = renderers.join(',');
  if (lastRenderers !== undefined && identity !== lastRenderers) rendererGeneration++;
  lastRenderers = identity;
  report.memory.push({ completedRounds, privateBytes, browserBytes, rendererBytes, rendererCount, rendererGeneration });
}
let browser;
try {
  await mkdir(resolve(root, '.cache'), { recursive: true });
  await mkdir(profile);
  await writeFile(resolve(profile, 'ui-settings.json'), JSON.stringify({ version: 1, introductionCompleted: true, automaticUpdateChecks: false }));
  const clientId = 'fixture_benchmark', token = randomBytes(32).toString('hex');
  const operations = Array.from({ length: journal }, () => ({
    clientId, operationId: randomUUID(), agentSessionId: 'agent_' + randomUUID(),
    workspaceId: 'ws_' + randomUUID(), tabId: 'tab_' + randomUUID(), state: 'completed', dispatched: true,
  }));
  await writeFile(resolve(profile, 'broker-state.json'), JSON.stringify({
    version: 1, clients: [{ id: clientId, name: 'Synthetic benchmark', tokenHash: sha(token) }],
    workspaces: [], accountGrants: [], operations,
  }));
  await writePrivateConfig(config, { clientId, token, pipe });
  await new Promise((ok, fail) => server.once('error', fail).listen(0, '127.0.0.1', ok));
  const url = 'http://127.0.0.1:' + server.address().port + '/';
  assert.equal(await pipeReady(), false, 'Benchmark pipe already in use');
  browser = spawn(binary, ['--user-data-dir=' + profile, '--broker-pipe=' + pipeName], { windowsHide: true, stdio: 'ignore' });
  await once(browser, 'spawn');
  await until(pipeReady, 'Browser control pipe');
  await client.connect(new BenchmarkTransport({ command: process.execPath,
    args: [resolve(root, 'adapter/dist/src/cli.js'), 'serve', '--config', config], stderr: 'pipe' }));
  const owners = [];
  for (let i=0; i<workers; i++) owners.push(await tool('worker_create', { name: 'Synthetic worker ' + i }));
  const pages = [];
  for (let i=0; i<tabs; i++) {
    const { agentSessionId, workspaceId } = owners[i % workers];
    const { tabId, ownershipGeneration } = await tool('tab_create', { agentSessionId, workspaceId, url });
    const scope = { agentSessionId, workspaceId, tabId };
    const observation = await until(async () => {
      const reply = await client.callTool({ name: 'xenon_observe', arguments: { ...scope, compact: true } });
      if (reply.isError && ['privacy_guard_initializing','page_changed','OBSERVATION_CHANGED'].includes(reply.structuredContent?.error?.code)) return false;
      assert(!reply.isError, 'Initial observation failed');
      return reply.structuredContent.nodes?.some(n => n.name === 'Count 0') && reply.structuredContent;
    }, 'Initial count for tab ' + (i + 1));
    pages.push({ scope, ownershipGeneration, observation });
    report.preparedTabs = pages.length;
  }
  const queue = [], latency = [], payload = [];
  await sampleMemory(browser.pid, 0);
  const start = performance.now();
  let nextSample = start + sampleSeconds * 1000;
  let completed = 0;
  while (soakMinutes ? performance.now() - start < soakMinutes * 60000 : completed < rounds) {
    const iteration = completed + 1;
    await together(pages, async page => {
      const target = page.observation.nodes.find(n => n.role === 'button' && n.name === 'Increment' && n.ref);
      assert(target, 'Missing visible button');
      const before = performance.now();
      const result = await tool('interact', { ...page.scope, ownershipGeneration: page.ownershipGeneration,
        operationId: randomUUID(), observationId: page.observation.observationId, action: 'click', elementRef: target.ref,
        observeAfter: { compact: true } });
      const elapsed = performance.now() - before;
      assert(result.observation?.nodes.some(n => n.name === 'Count ' + iteration), 'Click did not yield the expected page state');
      assert(Number.isFinite(result.timing?.queueMs), 'Queue timing missing');
      latency.push(elapsed);
      queue.push(result.timing.queueMs);
      payload.push(Buffer.byteLength(JSON.stringify(result)));
      page.observation = result.observation;
    });
    completed = iteration;
    if (soakMinutes && performance.now() >= nextSample) {
      await sampleMemory(browser.pid, completed);
      nextSample = performance.now() + sampleSeconds * 1000;
      console.log(JSON.stringify({ run, completed, verifiedClicks: latency.length, memory: report.memory.at(-1) }));
    }
  }
  const duration = performance.now() - start;
  await sampleMemory(browser.pid, completed);
  if (soakMinutes) report.memoryTrend = memoryTrend(report.memory, tabs);
  Object.assign(report, { completedRounds: completed, verifiedClicks: latency.length, durationMs: Math.round(duration),
    clicksPerSecond: Number((latency.length * 1000 / duration).toFixed(2)),
    queueMs: stats(queue), roundTripMs: stats(latency), structuredBytes: stats(payload) });
  for (const { agentSessionId } of owners) await tool('worker_retire', { agentSessionId });
  report.passed = true;
} catch (error) {
  console.error(error.message);
  process.exitCode = 1;
} finally {
  await client.close().catch(() => {});
  if (browser?.pid) {
    const exited = () => browser.exitCode !== null || browser.signalCode !== null;
    try {
      // Let CEF close its renderer processes and SQLite checkpoint normally.
      // Only address the PID we spawned, after checking its unique fixture pipe.
      assert(!exited(), 'Fixture browser exited before cleanup');
      const close = [
        "$ErrorActionPreference='Stop'",
        '$proc=Get-Process -Id ' + browser.pid,
        '$row=Get-CimInstance Win32_Process -Filter "ProcessId=' + browser.pid + '"',
        "if (!$row.CommandLine.Contains('--broker-pipe=" + pipeName + "')) { throw 'Wrong fixture' }",
        'if (!$proc.CloseMainWindow() -or !$proc.WaitForExit(20000)) { throw "Close failed" }',
      ].join('; ');
      try {
        await promisify(execFile)('powershell.exe', ['-NoProfile', '-NonInteractive', '-Command', close],
          { windowsHide: true, timeout: 30000 });
        report.gracefulExit = true;
      } catch {
        report.gracefulExit = false;
        if (!exited()) {
          await promisify(execFile)('taskkill.exe', ['/PID', String(browser.pid), '/T', '/F'],
            { windowsHide: true, timeout: 30000 }).catch(error => { report.taskkillError = error.code; });
        }
      }
      await until(exited, 'Fixture browser exit', 60000);
      await until(async () => !(await pipeReady()), 'Fixture pipe shutdown', 15000);
      report.cleanupVerified = true;
      const saved = JSON.parse(await readFile(resolve(profile, 'broker-state.json'), 'utf8'));
      if (saved.version === 3) {
        const db = new DatabaseSync(resolve(profile, 'broker-operations.sqlite3'), { readOnly: true });
        try {
          assert.equal(db.prepare('SELECT id FROM identity').get().id, saved.journalId);
          report.finalJournalSize = db.prepare('SELECT COUNT(*) AS n FROM entries').get().n;
        } finally { db.close(); }
      } else report.finalJournalSize = saved.operations.length;
      if (report.passed) assert.equal(report.finalJournalSize, Math.min(4096, journal + report.verifiedClicks));
    } catch (error) {
      report.passed = false;
      console.error(error.message);
      if (!exited()) browser.unref();
    }
  }
  server.close();
  server.closeAllConnections();
  if (JSON.stringify(report.sha256) !== JSON.stringify(await hashes())) {
    report.passed = false;
    console.error('Browser changed during the run');
  }
  if (!report.passed) process.exitCode = 1;
  await mkdir(resolve(root, 'out'), { recursive: true });
  await writeFile(resolve(root, 'out', run + '.json'), JSON.stringify(report, null, 2));
  console.log(JSON.stringify(report));
}
