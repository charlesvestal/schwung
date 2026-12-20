// The JS half of the min_host_version check (#643). Runs the same table as
// test_host_version.c, so the C and JS comparators cannot drift.
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import { dirname, join } from 'node:path';
import { compareVersions, hostTooOld, moduleNeedsHost, needsHostLabel }
    from '../../src/shared/host_compat.mjs';

const here = dirname(fileURLToPath(import.meta.url));

test('compareVersions matches the shared table', () => {
    const lines = readFileSync(join(here, 'host_version_cases.txt'), 'utf8').split('\n');
    let n = 0;
    for (const line of lines) {
        if (!line.trim() || line.startsWith('#')) continue;
        const [a, b, want] = line.trim().split(/\s+/);
        const pa = a === '-' ? '' : a;
        const pb = b === '-' ? '' : b;
        assert.equal(compareVersions(pa, pb), Number(want), `compare(${pa}, ${pb})`);
        n++;
    }
    assert.ok(n >= 15, `table too short: ${n}`);
});

test('hostTooOld is permissive when the host version is unknown', () => {
    assert.equal(hostTooOld('1.10.0', '1.9.4\n'), true);
    assert.equal(hostTooOld('1.9.4', '1.9.4'), false);
    assert.equal(hostTooOld('1.2.0', '1.9.4'), false);
    assert.equal(hostTooOld('', '1.0.0'), false);
    assert.equal(hostTooOld('99.0.0', ''), false);
    assert.equal(hostTooOld('99.0.0', 'unknown\n'), false);
    assert.equal(hostTooOld('99.0.0', null), false);
});

test('moduleNeedsHost reads only a string min_host_version', () => {
    assert.equal(moduleNeedsHost({ min_host_version: '2.0.0' }, '1.9.4'), '2.0.0');
    assert.equal(moduleNeedsHost({ min_host_version: '1.0.0' }, '1.9.4'), '');
    assert.equal(moduleNeedsHost({}, '1.9.4'), '');
    assert.equal(moduleNeedsHost({ min_host_version: 2 }, '1.9.4'), '');
    assert.equal(moduleNeedsHost({ boot_target: { min_host_version: '9.0.0' } }, '1.9.4'), '');
    assert.equal(moduleNeedsHost(null, '1.9.4'), '');
});

test('needsHostLabel names the version only when needed', () => {
    assert.equal(needsHostLabel('Braids', ''), 'Braids');
    assert.equal(needsHostLabel('Braids', '2.0.0'), 'Braids (needs 2.0.0)');
});
