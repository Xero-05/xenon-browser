// Fit private bytes against verified clicks, using only the last half of
// the workload and a stable set of renderers. This is a diagnostic, not a
// pass/fail threshold. Allocator capacity can grow without a live object leak.
export function memoryTrend(samples, tabs) {
  const last = samples.at(-1);
  if (!last?.completedRounds) return null;
  const points = samples.filter((s, i) =>
    s.rendererGeneration === last.rendererGeneration &&
    s.completedRounds >= last.completedRounds / 2 &&
    s.completedRounds !== samples[i + 1]?.completedRounds);
  if (points.length < 3) return null;

  const mean = f => points.reduce((sum, s) => sum + f(s), 0) / points.length;
  const center = mean(s => s.completedRounds);
  const variance = mean(s => (s.completedRounds - center) ** 2);
  function rate(key) {
    const baseline = mean(s => s[key]);
    const covariance = mean(s => (s.completedRounds - center) * (s[key] - baseline));
    return Math.round(covariance / variance / tabs);
  }
  const firstRound = points[0].completedRounds, lastRound = last.completedRounds;
  return {
    samples: points.length, firstRound, lastRound, clicks: (lastRound - firstRound) * tabs,
    rendererBytesPerClick: rate('rendererBytes'), browserBytesPerClick: rate('browserBytes')
  };
}
