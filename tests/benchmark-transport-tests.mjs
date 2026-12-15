import { test } from 'node:test';
import assert from 'node:assert/strict';
import { BenchmarkTransport } from './fixtures/benchmark-transport.mjs';

// Delay reads to fill the OS pipe. The peer deliberately withholds responses
// until it has received every request, so serializing whole RPCs would deadlock.
test('63 concurrent requests respect stdio backpressure and keep independent replies', { timeout: 30000 }, async () => {
  const warnings = [];
  const check = warning => {
    if (warning.name === 'MaxListenersExceededWarning' && warning.type === 'drain') warnings.push(warning);
  };
  const peer = String.raw`
    setTimeout(() => {
      const lines = require('node:readline').createInterface({ input: process.stdin });
      const ids = [];
      lines.on('line', line => {
        ids.push(JSON.parse(line).id);
        if (ids.length === 63) {
          for (const id of ids.reverse()) console.log(JSON.stringify({ jsonrpc: '2.0', id, result: {} }));
        }
      });
    }, 250);
  `;
  const transport = new BenchmarkTransport({ command: process.execPath, args: ['-e', peer] });
  const ids = Array.from({ length: 63 }, (_, i) => i + 1);
  const received = [];
  const done = Promise.withResolvers();
  transport.onmessage = message => {
    received.push(message.id);
    if (received.length === ids.length) done.resolve();
  };
  transport.onerror = done.reject;
  process.on('warning', check);
  try {
    await transport.start();
    await Promise.all(ids.map(id => transport.send({ jsonrpc: '2.0', method: 'test', id,
      params: { text: 'x'.repeat(65536) } })));
    await done.promise;
    assert.deepEqual(received, [...ids].reverse());
    assert.equal(warnings.length, 0);
  } finally {
    process.off('warning', check);
    await transport.close();
  }
});
