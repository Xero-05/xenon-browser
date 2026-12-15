import test from 'node:test';
import assert from 'node:assert/strict';
import { connectionSummary, hostSnippet } from '../src/host-setup.js';
import type { BrokerTransport } from '../src/ipc.js';

test('host snippets use absolute paths and keep each argument separate', () => {
  const node = 'C:\\Xenon Browser\\runtime\\node.exe';
  const adapter = 'C:\\Xenon Browser\\adapter\\dist\\src\\cli.js';
  const path = 'C:\\Users\\测试\\Application Data\\agent.json';
  const args = [adapter, 'serve', '--config', path];
  assert.deepEqual(JSON.parse(hostSnippet('json', node, adapter, path)), { mcpServers: { xenon: { command: node, args } } });
  const toml = hostSnippet('toml', node, adapter, path).split('\n');
  assert.equal(toml[0], '[mcp_servers.xenon]');
  assert.equal(JSON.parse(toml[1]!.slice('command = '.length)), node);
  assert.deepEqual(JSON.parse(toml[2]!.slice('args = '.length)), args);
});

test('connection diagnostics read only granted metadata and do not echo worker or workspace details', async () => {
  const calls: string[] = [];
  const policy = { interaction: false, automaticWorkspaces: false, maxWorkers: 4, maxAutomaticWorkspaces: 4 };
  const workspaces: unknown[] = [];
  const transport: BrokerTransport = { close() {}, async call(method) {
    calls.push(method);
    if (method === 'workers.list') return { ok: true, result: {
      clientPolicy: policy, clientConnectedWorkerCount: 4, clientAutomaticWorkspaceCount: 4, workers: [{ name: 'private-name' }],
    } };
    return { ok: true, result: { workspaces } };
  } };
  const initial = await connectionSummary(transport);
  assert.deepEqual(calls, ['workers.list', 'workspaces.list']);
  assert.match(initial, /Share a workspace/);
  assert.match(initial, /interaction is disabled/);
  assert.match(initial, /worker limit is full/);
  policy.interaction = policy.automaticWorkspaces = true;
  workspaces.push({ displayName: 'private-workspace', effectivePermissions: { interaction: true } });
  const full = await connectionSummary(transport);
  assert.match(full, /1 interactive/);
  assert.match(full, /Automatic workspace quota reached/);
  assert.doesNotMatch(initial + full, /private-/);
  await assert.rejects(connectionSummary({ close() {}, async call() { return { ok: false, error: { code: 'BAD', message: 'private-text' } }; } }), /Could not read client permissions/);
});
