// build-sea.mjs copies the running node executable before it injects the CLI.
// A universal Mach-O must come out as this machine's slice only, byte for byte,
// because postject refuses a file that holds the SEA fuse more than once.
// A single-architecture executable must come out unchanged.
// A node with a shared libnode must be refused with the fix; a static one must not.
//
// macOS only: it builds a universal fixture with lipo from the running node and
// the other-architecture slice of /usr/bin/true.
//
// Exit 0 = every arm held; 1 = a failure; 2 = the harness could not run.
//
//   node Tests/Mcp/sea-node-binary-check.mjs

import { execFileSync } from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..', '..');

// lipo's names for this machine's slice and for the other slice of /usr/bin/true.
const kHostArchByNodeArch = { arm64: 'arm64', x64: 'x86_64' };
const kOtherArchByNodeArch = { arm64: 'x86_64', x64: 'arm64e' };

const failures = [];
function check(label, condition, detail) {
    if (!condition) failures.push(`${label}\n    ${detail}`);
}

function archsOf(file) {
    return execFileSync('lipo', ['-archs', file], { encoding: 'utf8' }).trim();
}

let workDir;
try {
    if (process.platform !== 'darwin') throw new Error('this check runs on macOS only');
    const hostArch = kHostArchByNodeArch[process.arch];
    const otherArch = kOtherArchByNodeArch[process.arch];
    if (!hostArch) throw new Error(`no lipo architecture is known for process.arch '${process.arch}'`);

    const { copyNodeExecutable, sharedLibnodeRefusal } = await import(
        path.join(repoRoot, 'mcp', 'scripts', 'sea-node-binary.mjs'));

    workDir = fs.mkdtempSync(path.join(os.tmpdir(), 'ge-sea-node-check-'));
    const hostSlice = path.join(workDir, 'host-slice');
    if (archsOf(process.execPath).split(/\s+/).length > 1) {
        execFileSync('lipo', [process.execPath, '-thin', hostArch, '-output', hostSlice]);
    } else {
        fs.copyFileSync(process.execPath, hostSlice);
    }
    const otherSlice = path.join(workDir, 'other-slice');
    execFileSync('lipo', ['/usr/bin/true', '-thin', otherArch, '-output', otherSlice]);
    const universal = path.join(workDir, 'universal');
    execFileSync('lipo', ['-create', hostSlice, otherSlice, '-output', universal]);

    const fromUniversal = path.join(workDir, 'from-universal');
    copyNodeExecutable(universal, fromUniversal);
    check('a universal executable keeps only this machine\'s slice',
          archsOf(fromUniversal) === hostArch,
          `lipo -archs: '${archsOf(fromUniversal)}', expected '${hostArch}'`);
    check('the kept slice is the host slice byte for byte',
          fs.readFileSync(fromUniversal).equals(fs.readFileSync(hostSlice)),
          'the copied slice differs from the host slice');

    const fromThin = path.join(workDir, 'from-thin');
    copyNodeExecutable(hostSlice, fromThin);
    check('a single-architecture executable is copied unchanged',
          fs.readFileSync(fromThin).equals(fs.readFileSync(hostSlice)),
          'the copy differs from its source');

    check('a node with a shared libnode is refused with the fix',
          sharedLibnodeRefusal('node', { variables: { node_shared: true } }).includes('-DGE_NODE_EXECUTABLE'),
          'no refusal that names -DGE_NODE_EXECUTABLE');
    check('a node with a static libnode is not refused',
          sharedLibnodeRefusal('node', { variables: { node_shared: false } }) === '',
          'a node with a static libnode was refused');
} catch (e) {
    console.error(`harness could not run: ${e.message}`);
    process.exit(2);
} finally {
    if (workDir) fs.rmSync(workDir, { recursive: true, force: true });
}

if (failures.length) {
    console.error(`FAIL: ${failures.length} arm(s)\n  ${failures.join('\n  ')}`);
    process.exit(1);
}
console.log('PASS: a universal node keeps only this machine\'s slice; a single-architecture node is copied unchanged; ' +
            'a shared libnode is refused with the fix');
