import test from 'node:test';
import assert from 'node:assert/strict';
import { compareCef } from '../scripts/check-cef.mjs';

const build = (version, channel = 'stable', suffix = 'xz') => ({
  cef_version: version, channel,
  files: [{ type: 'minimal', name: 'cef_binary_' + version + '_windows64_minimal.tar.' + suffix }],
});
const a = '154.0.9+g1234abc+chromium-154.0.8037.98';
const b = '154.0.10+g5678abc+chromium-154.0.8037.102';
const index = (...versions) => ({ windows64: { versions } });

test('CEF maintenance checks compare stable Windows distributions numerically, independent of order', () => {
  const releases = index(build(a, 'stable', 'bz2'), build('155.0.1+g1111111+chromium-155.0.1.1', 'beta'),
    build(b), build('157.1.2+g2222222+chromium-157.0.2.3','stable','zip'), build(a));
  assert.deepEqual(compareCef(a, releases), { pinned: a, stable: b, archive: build(b).files[0].name, status: 'update available' });
  assert.equal(compareCef(b, releases).status, 'current');
  assert.equal(compareCef(b, index(build(a))).status, 'review index and pin');
  assert.equal(compareCef(a, index(build(a,'stable','bz2'))).status, 'current');
  assert.throws(() => compareCef(a, index(build(b, 'beta'))), /No stable/);
  assert.throws(() => compareCef('invalid', releases), /Unrecognized/);
});
