// node --test Tests/EditorHarness/lib/ipc.test.mjs
import { test, after } from 'node:test';
import assert from 'node:assert/strict';
import net from 'node:net';

const kLargeReplyChunks = 32;
const kLargeReplyChunkBytes = 128 * 1024;
const kChunkGapMs = 1;

// A stand-in debug server on 127.0.0.1 at a port the operating system gives. Each
// request line goes to `answer(socket, request)`, which the test that runs sets.
let answer = () => {};
const sockets = [];
const server = net.createServer((socket) => {
    sockets.push(socket);
    socket.setNoDelay(true);
    socket.on('error', () => {});
    let buffer = '';
    socket.on('data', (data) => {
        buffer += data.toString();
        const lines = buffer.split('\n');
        buffer = lines.pop();
        for (const line of lines.filter(line => line.trim()))
            answer(socket, JSON.parse(line));
    });
});
await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
after(() => {
    for (const socket of sockets) socket.destroy();
    return new Promise(resolve => server.close(resolve));
});

// The harness client reads its port from the environment when the module loads.
process.env.GE_EDITOR_DEBUG_PORT = String(server.address().port);
const { ipc } = await import('./ipc.mjs');

function replyLine(request, result) {
    return JSON.stringify({ id: request.id, ok: true, result }) + '\n';
}

function sleep(ms) { return new Promise(resolve => setTimeout(resolve, ms)); }

test('a character split across two packets is read whole', async () => {
    answer = (socket, request) => {
        const bytes = Buffer.from(replyLine(request, { label: 'sky light 20°' }));
        // Split inside the two bytes of the degree sign.
        const split = bytes.indexOf(Buffer.from('°')) + 1;
        socket.write(bytes.subarray(0, split));
        setTimeout(() => socket.write(bytes.subarray(split)), 30);
    };
    assert.deepEqual(await ipc('get_render_stats'), { label: 'sky light 20°' });
});

test('a large reply in many packets is split into lines once, not once per packet', async (t) => {
    const payload = 'A'.repeat(kLargeReplyChunks * kLargeReplyChunkBytes);
    answer = async (socket, request) => {
        const bytes = Buffer.from(replyLine(request, { pngBase64: payload }));
        for (let offset = 0; offset < bytes.length; offset += kLargeReplyChunkBytes) {
            socket.write(bytes.subarray(offset, offset + kLargeReplyChunkBytes));
            await sleep(kChunkGapMs);
        }
    };
    // Count the characters that line splits scan while the reply arrives. A
    // linear read scans the reply about once; a read that splits its whole
    // buffer at each packet scans it many times.
    const split = String.prototype.split;
    let scanned = 0;
    String.prototype.split = function (separator, limit) {
        if (separator === '\n') scanned += this.length;
        return split.call(this, separator, limit);
    };
    t.after(() => { String.prototype.split = split; });
    const reply = await ipc('take_screenshot', {}, { timeoutMs: 60000 });
    String.prototype.split = split;
    assert.equal(reply.pngBase64.length, payload.length);
    assert.ok(scanned <= 2 * payload.length, `line splits scanned ${scanned} characters for a ${payload.length}-character reply`);
});
