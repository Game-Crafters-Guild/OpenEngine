// Ends a test process that takes too much memory or time. For a failed assert.deepEqual or assert.equal node writes the
// difference of both values as text: for an object that reaches the stub's memory that takes tens of GB, outside the
// heap that --max-old-space-size bounds, and it blocks the main thread. So a worker watches; stub-abi.ts imports this.

import { Worker } from 'node:worker_threads';

const kMaxBytes = 3 * 1024 ** 3, kMaxSeconds = 300;

const kWatch = `
const fs = require('node:fs'), { maxBytes, maxSeconds } = require('node:worker_threads').workerData;
const toMB = (bytes) => Math.round(bytes / 1024 ** 2);
setInterval(() => {
    const bytes = process.memoryUsage.rss(), seconds = performance.now() / 1000;
    if (bytes <= maxBytes && seconds <= maxSeconds) return;
    const text = bytes > maxBytes
        ? \`uses \${toMB(bytes)} MB, more than \${toMB(maxBytes)} MB, and was ended. A failing assert.deepEqual or assert.equal on an \` +
          'object that reaches the engine or its memory does this: compare its names first, then its numbers one by one.'
        : \`ran for more than \${maxSeconds} s, and was ended. Look for a loop or a timer that does not end.\`;
    // The write throws when nobody reads the error output any more. The process ends then too.
    try { fs.writeSync(2, \`\\nThe test process \${text}\\n\`); } finally { process.kill(process.pid, 'SIGKILL'); }
}, 100);`;

/** Ends this process when it uses more than `maxBytes` or runs for more than `maxSeconds`, also while its main thread is busy. */
export function boundProcess(maxBytes, maxSeconds) {
    // Without the options of this process: --input-type=module would make the text above a module, which has no require.
    new Worker(kWatch, { eval: true, execArgv: [], workerData: { maxBytes, maxSeconds } }).unref();
}

boundProcess(kMaxBytes, kMaxSeconds);
