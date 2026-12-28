// The bound of the test process: a test that takes too much memory or time ends with a text that says what to do.

import assert from 'node:assert/strict';
import { spawn, spawnSync } from 'node:child_process';
import { once } from 'node:events';
import test from 'node:test';

const kBound = new URL('./process-bound.mjs', import.meta.url).href;
const kStub = new URL('../dist/test/stub-abi.js', import.meta.url).href;

/** Runs `code` in a node process of its own and gives its exit code and its error text. */
function run(code) {
    const child = spawnSync(process.execPath, ['--input-type=module', '--eval', code], { encoding: 'utf8', timeout: 120_000 });
    return { status: child.status, text: child.stderr };
}

/** Keeps the main thread busy, as the text of a failed assertion does. */
const kBusy = 'const end = Date.now() + 20_000; while (Date.now() < end);';

test('a test process that takes too much memory is ended while its main thread is busy, and says what to compare', () => {
    const { status, text } = run(`import { boundProcess } from '${kBound}'; boundProcess(256 * 1024 ** 2, 600);
        const taken = new Uint8Array(512 * 1024 ** 2).fill(1); ${kBusy}`);
    assert.notEqual(status, 0);
    assert.match(text, /uses \d+ MB, more than 256 MB, and was ended\. .*compare its names first/);
});

test('a test process that runs too long is ended', () => {
    const { status, text } = run(`import { boundProcess } from '${kBound}'; boundProcess(3 * 1024 ** 3, 1); ${kBusy}`);
    assert.notEqual(status, 0);
    assert.match(text, /ran for more than 1 s, and was ended/);
});

test('a test process whose error output nobody reads is ended too', async () => {
    const child = spawn(process.execPath, ['--input-type=module', '--eval',
        `import { writeSync } from 'node:fs'; import { boundProcess } from '${kBound}';
        boundProcess(3 * 1024 ** 3, 1); ${kBusy} writeSync(1, 'the loop came to its end');`]);
    child.stderr.destroy();
    let output = '';
    child.stdout.on('data', (part) => { output += part; });
    await once(child, 'close');
    assert.equal(output, '');
});

test('the stub bounds each process that has it, and the bound does not keep the process alive', () => {
    const { status, text } = run(`import threads from 'node:worker_threads'; import { syncBuiltinESMExports } from 'node:module';
        const { Worker } = threads;
        threads.Worker = class extends Worker { constructor(code, options) { super(code, options); console.error('bound', options.workerData.maxBytes); } };
        syncBuiltinESMExports();
        await import('${kStub}');`);
    assert.equal(status, 0);
    assert.match(text, /^bound 3221225472$/m);
});
