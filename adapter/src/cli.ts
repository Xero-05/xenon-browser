#!/usr/bin/env node
import { parseArgs } from 'node:util';
import { mkdir } from 'node:fs/promises';
import { dirname, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';
import { connectionSummary, hostSnippet } from './host-setup.js';
import { serveStdio } from '@modelcontextprotocol/server/stdio';
import { BrokerError, DEFAULT_PIPE, PipeTransport, readClientConfig } from './ipc.js';
import { createServer } from './server.js';
import { writePrivateConfig } from './private-config.js';
import { DeferredEvidenceExporter } from './evidence-export.js';

const { values, positionals } = parseArgs({ allowPositionals: true, options: {
  config: { type: 'string' }, pipe: { type: 'string' }, name: { type: 'string' }, output: { type: 'string' }, help: { type: 'boolean' },
  'evidence-dir': { type: 'string' }, 'evidence-root': { type: 'string' },
  format: { type: 'string' },
}});
async function main() {
  if (values.help) {
    process.stderr.write('Xenon MCP\n  pair --name "Agent app" --output <private-config.json> [--pipe <local-pipe>] [--format json|toml]\n  check --config <private-config.json> [--format json|toml]\n  serve --config <private-config.json> [--evidence-dir <new-private-directory> | --evidence-root <existing-parent-directory>]\nPairing requires approval in the native Xenon control window. Evidence export is opt-in and bounded; captures task arguments and authorized results. Keep both private.\n');
    return;
  }
  const command = positionals[0] ?? 'serve';
  if (positionals.length > 1 || !['pair', 'check', 'serve'].includes(command))
    throw new BrokerError('INVALID_ARGUMENTS', 'Choose pair, check or serve. See --help.');
  const format = values.format;
  if (format !== undefined && (command === 'serve' || (format !== 'json' && format !== 'toml')))
    throw new BrokerError('INVALID_ARGUMENTS', 'Use --format json or --format toml with pair or check.');
  const showHost = (path: string) => {
    if (format) process.stderr.write(hostSnippet(format, process.execPath, fileURLToPath(import.meta.url), path) + '\n');
  };
  if (command === 'check') {
    if (!values.config || values.pipe !== undefined || values['evidence-dir'] !== undefined || values['evidence-root'] !== undefined)
      throw new BrokerError('INVALID_ARGUMENTS', 'Use check --config <private-config.json> [--format json|toml].');
    const path = resolve(values.config);
    const config = await readClientConfig(path).catch(() => {
      throw new BrokerError('INVALID_CONFIG', 'Cannot read the pairing file. Verify its location or pair this host in Xenon Controls.');
    });
    const transport = new PipeTransport(config.pipe);
    try {
      await transport.connect(config);
      process.stderr.write(await connectionSummary(transport) + '\n');
      showHost(path);
    } finally { transport.close(); }
    return;
  }
  if (command === 'pair') {
    if (!values.output || !values.name) throw new BrokerError('ARGUMENT_REQUIRED', 'pair requires --name and --output.');
    const pipe = values.pipe ?? DEFAULT_PIPE;
    if (!pipe.startsWith('\\\\.\\pipe\\')) throw new BrokerError('INVALID_PIPE', 'Only local named pipes are supported.');
    const transport = new PipeTransport(pipe);
    await transport.connect();
    process.stderr.write('Approve this connection in Xenon Controls.\n');
    try {
      const result = await transport.call('pair.request', { name: values.name }, 300_000);
      if (!result.ok) throw new BrokerError(result.error.code, result.error.message);
      const config = { clientId: result.result.clientId, token: result.result.token, pipe };
      if (typeof config.clientId !== 'string' || typeof config.token !== 'string') throw new BrokerError('INVALID_RESPONSE', 'Pairing response is invalid.');
      const path = resolve(values.output);
      await mkdir(dirname(path), { recursive: true });
      await writePrivateConfig(path, config as { clientId: string; token: string; pipe: string });
      process.stderr.write('Pairing saved. Configure your MCP client to run this adapter with serve --config and the private configuration path.\n');
      showHost(path);
    } finally { transport.close(); }
    return;
  }
  if (!values.config) throw new BrokerError('ARGUMENT_REQUIRED', 'serve requires --config. Run pair first.');
  if (values['evidence-dir'] !== undefined && values['evidence-root'] !== undefined)
    throw new BrokerError('INVALID_ARGUMENTS', 'Use either --evidence-dir or --evidence-root, not both.');
  if (values['evidence-dir'] === '' || values['evidence-root'] === '')
    throw new BrokerError('INVALID_ARGUMENTS', 'Evidence directory path must not be empty.');
  const config = await readClientConfig(values.config);
  const evidence = values['evidence-dir']
    ? new DeferredEvidenceExporter(values['evidence-dir'])
    : values['evidence-root']
      ? DeferredEvidenceExporter.fromRoot(values['evidence-root'])
      : undefined;
  const transport = new PipeTransport(values.pipe ?? config.pipe ?? DEFAULT_PIPE);
  await transport.connect(config);
  process.on('SIGINT', () => { transport.close(); process.exit(0); });
  process.on('SIGTERM', () => { transport.close(); process.exit(0); });
  process.stdin.on('end', () => transport.close());
  await serveStdio(({ era }) => createServer(transport, era, evidence), { legacy: 'serve' });
}
main().catch(error => {
  const safe = error instanceof BrokerError ? `${error.code}: ${error.message}` : 'STARTUP_ERROR: Xenon MCP could not start. Check configuration and browser availability.';
  process.stderr.write(safe + '\n');
  process.exitCode = 1;
});
