// A help call of mcp/ge.mjs in a checkout without the npm packages installs nothing, builds nothing
// and names the commands that do. A command that needs the tools still starts the install.
//
// ge.mjs runs from a copy in a temporary folder, and a stand-in for npm records each call: no network.
//
// Exit 0 = every arm held; 1 = a failure; 2 = the harness could not run.
//
//   node Tests/Mcp/help-installs-nothing-check.mjs

import { spawnSync } from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..', '..');
const kExitOk = 0;
const kExitUsage = 2;
const kRunCapMs = 20_000;

const failures = [];
function check(label, condition, detail) {
    if (!condition) failures.push(`${label}\n    ${detail}`);
}

let workDir;
try {
    workDir = fs.mkdtempSync(path.join(os.tmpdir(), 'ge-help-check-'));
    const mcpDir = path.join(workDir, 'mcp');
    fs.mkdirSync(path.join(mcpDir, 'src'), { recursive: true });
    for (const name of ['ge.mjs', 'package.json']) fs.copyFileSync(path.join(repoRoot, 'mcp', name), path.join(mcpDir, name));
    const checkout = fs.readdirSync(mcpDir).sort().join(' ');

    const binDir = path.join(workDir, 'bin');
    const npmCalls = path.join(workDir, 'npm-calls.txt');
    fs.mkdirSync(binDir);
    fs.writeFileSync(path.join(binDir, 'npm.cmd'), `@echo %*>>"${npmCalls}"\r\n@exit /b 1\r\n`);
    fs.writeFileSync(path.join(binDir, 'npm'), `#!/bin/sh\necho "$@" >> "${npmCalls}"\nexit 1\n`, { mode: 0o755 });

    // Windows keeps the search path under Path or PATH: a second spelling would leave the real npm in reach.
    const env = Object.fromEntries(Object.entries(process.env).filter(([name]) => !/^(path$|GE_CLI_)/i.test(name)));
    env.PATH = binDir + path.delimiter + (process.env.PATH ?? '');
    const run = (args) => {
        fs.rmSync(npmCalls, { force: true });
        const result = spawnSync(process.execPath, [path.join(mcpDir, 'ge.mjs'), ...args], { encoding: 'utf8', env, timeout: kRunCapMs });
        if (result.error) throw result.error;
        return { ...result, npm: fs.existsSync(npmCalls) ? fs.readFileSync(npmCalls, 'utf8').trim() : '' };
    };

    for (const [args, exitCode] of [[['--help'], kExitOk], [['-h'], kExitOk], [['help'], kExitOk], [['help', 'get_log'], kExitOk],
                                    [['get_log', '--help'], kExitOk], [[], kExitUsage]]) {
        const call = `ge.mjs ${args.join(' ')}`.trim();
        const result = run(args);
        check(`${call}: npm does not run`, result.npm === '', `npm ran with: ${result.npm}`);
        check(`${call}: the checkout stays as it was`, fs.readdirSync(mcpDir).sort().join(' ') === checkout,
              `mcp/ holds: ${fs.readdirSync(mcpDir).join(' ')}`);
        check(`${call}: the text names the install`, result.stdout.includes('npm --prefix mcp ci'),
              `stdout: ${result.stdout.trim()}  stderr: ${result.stderr.trim()}`);
        check(`${call}: the exit code is ${exitCode}`, result.status === exitCode, `exit ${result.status}`);
    }

    const command = run(['get_editor_state']);
    check('a command installs the packages', command.npm.startsWith('ci '), `npm ran with: '${command.npm}'`);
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
console.log('PASS: a help call without the npm packages installs nothing and names the install; a command installs them');
