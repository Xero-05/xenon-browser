import { BrokerError, type BrokerTransport } from './ipc.js';

export function hostSnippet(format: 'json' | 'toml', command: string, adapter: string, config: string): string {
  const args = [adapter, 'serve', '--config', config];
  if (format === 'toml') {
    // JSON quoting also escapes backslashes and quotes in TOML basic strings.
    const quote = (value: string) => JSON.stringify(value).replaceAll('\x7f', '\\u007f');
    return ['[mcp_servers.xenon]', 'command = ' + quote(command), 'args = [' + args.map(quote).join(', ') + ']'].join('\n');
  }
  return JSON.stringify({ mcpServers: { xenon: { command, args } } }, null, 2);
}

// Print only counts and fixed copy. Never echo names, IDs, tokens or raw replies.
export async function connectionSummary(transport: BrokerTransport): Promise<string> {
  const workers = await transport.call('workers.list', {}, 5000);
  const grants = await transport.call('workspaces.list', {}, 5000);
  const invalid = new BrokerError('CHECK_FAILED', 'Could not read client permissions. Check the pairing in Xenon Controls.');
  if (!workers.ok || !grants.ok) throw invalid;
  const policy = workers.result.clientPolicy;
  const workspaces = grants.result.workspaces;
  if (!policy || typeof policy !== 'object' || !Array.isArray(workspaces)) throw invalid;
  const { interaction, automaticWorkspaces, maxAutomaticWorkspaces, maxWorkers } = policy as Record<string, unknown>;
  const used = workers.result.clientAutomaticWorkspaceCount;
  const connected = workers.result.clientConnectedWorkerCount;
  const count = (n: unknown): n is number => typeof n === 'number' && Number.isSafeInteger(n) && n >= 0;
  if (typeof interaction !== 'boolean' || typeof automaticWorkspaces !== 'boolean' ||
      !count(maxAutomaticWorkspaces) || !count(maxWorkers) || !count(used) || !count(connected)) throw invalid;
  const interactive = workspaces.filter(row => row?.effectivePermissions?.interaction === true).length;
  const lines = [
    'Connected to Xenon. Pairing accepted.',
    'Granted workspaces: ' + workspaces.length + ' (' + interactive + ' interactive).',
    'Connected workers: ' + connected + (maxWorkers ? ' of ' + maxWorkers : '') + '.',
    'Automatic workspaces: ' + (automaticWorkspaces ? used + (maxAutomaticWorkspaces ? ' of ' + maxAutomaticWorkspaces : '') : 'disabled') + '.',
  ];
  if (maxWorkers && connected >= maxWorkers) lines.push('The client worker limit is full. Retire a finished worker to free a slot.');
  if (automaticWorkspaces && maxAutomaticWorkspaces && used >= maxAutomaticWorkspaces)
    lines.push('Automatic workspace quota reached. Reuse a granted workspace. Retiring a worker keeps its workspace.');
  if (!automaticWorkspaces && !workspaces.length) lines.push('Share a workspace in Controls > Workspaces to let this host observe tabs.');
  if (!interaction) lines.push('Page interaction is disabled for this client. Review access in Controls > Clients > Configure.');
  else if (!interactive && !automaticWorkspaces) lines.push('For page interaction, also allow this client in Controls > Workspaces > Configure.');
  return lines.join('\n');
}
