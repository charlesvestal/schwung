/*
 * host_compat.mjs - version comparison and the module min_host_version check.
 *
 * A module may declare "min_host_version" at the top level of its module.json
 * (#643). The shadow UI uses moduleNeedsHost() to mark such a module in its
 * pickers and to refuse loading its UI; the native load paths make the same
 * decision in C (src/host/host_version.h). Both run the shared table in
 * tests/host/host_version_cases.txt, so the two cannot drift.
 *
 * Pure: no std/os imports, so node can run it.
 */

/* Compare dotted versions: 1 if a > b, -1 if a < b, 0 if equal.
 * A leading "v" is ignored, each part is its leading digits ("0-beta" is 0),
 * and a missing part is 0, so "1.2" equals "1.2.0". */
export function compareVersions(a, b) {
    const parts = (v) => String(v == null ? '' : v).replace(/^[vV]/, '').split('.')
        .map(n => parseInt(n, 10) || 0);
    const partsA = parts(a);
    const partsB = parts(b);
    for (let i = 0; i < Math.max(partsA.length, partsB.length); i++) {
        const numA = partsA[i] || 0;
        const numB = partsB[i] || 0;
        if (numA > numB) return 1;
        if (numA < numB) return -1;
    }
    return 0;
}

/* The host version as read from host/version.txt, or "" when it is not
 * known. Unknown is permissive: nothing is refused. */
export function normalizeHostVersion(text) {
    const v = String(text == null ? '' : text).trim();
    return v === 'unknown' ? '' : v;
}

/* True when minVersion is set, the host version is known, and minVersion is
 * newer than it. */
export function hostTooOld(minVersion, hostVersion) {
    if (!minVersion) return false;
    const host = normalizeHostVersion(hostVersion);
    if (!host) return false;
    return compareVersions(minVersion, host) > 0;
}

/* The min_host_version a parsed module.json declares and this host does not
 * meet, or "" if it can load. */
export function moduleNeedsHost(moduleJson, hostVersion) {
    const min = moduleJson && typeof moduleJson.min_host_version === 'string'
        ? moduleJson.min_host_version.trim() : '';
    return hostTooOld(min, hostVersion) ? min : '';
}

/* The text shown in place of a module's name in a list. */
export function needsHostLabel(name, need) {
    return need ? `${name} (needs ${need})` : name;
}

/* The one-line reason given when a load is refused. */
export function needsHostMessage(name, need) {
    return `${name} needs Schwung ${need} or later. Update Schwung in the web manager.`;
}
