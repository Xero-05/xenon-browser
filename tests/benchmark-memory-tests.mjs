import { test } from 'node:test';
import assert from 'node:assert/strict';
import { memoryTrend } from './fixtures/benchmark-memory.mjs';

const mark = (rounds, generation = 0) => ({
  completedRounds: rounds, rendererGeneration: generation,
  rendererBytes: 100000 + rounds * 1600, browserBytes: 200000 - rounds * 12
});

test('memory trend excludes startup and divides by verified clicks across all tabs', () => {
  const samples = [{ ...mark(0), rendererBytes: 9000000 }, mark(4), mark(5), mark(6), mark(9), mark(10)];
  assert.deepEqual(memoryTrend(samples, 4), {
    samples: 4, firstRound: 5, lastRound: 10, clicks: 20,
    rendererBytesPerClick: 400, browserBytesPerClick: -3
  });
});

test('a replacement renderer starts a new window even with the same process count', () => {
  const samples = [mark(5), mark(6), mark(7), mark(8, 1), mark(9, 1)];
  assert.equal(memoryTrend(samples, 2), null);
  assert.equal(memoryTrend([...samples, mark(10, 1)], 2).firstRound, 8);
});

test('a short run or a duplicate end sample cannot establish a trend', () => {
  assert.equal(memoryTrend([], 1), null);
  assert.equal(memoryTrend([mark(0), mark(10)], 1), null);
  assert.equal(memoryTrend([mark(5), mark(10), mark(10)], 1), null);
});
