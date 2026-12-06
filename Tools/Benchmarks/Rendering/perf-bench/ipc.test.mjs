// node --test Tools/Benchmarks/Rendering/perf-bench/*.test.mjs
import { test } from 'node:test';
import assert from 'node:assert/strict';
import net from 'node:net';
import { makeIpc, makeIpcReads } from './ipc.mjs';

const kShortTimeoutMs = 300;
const kPacketGapMs = 30;
// Half the packet gap: a timer can fire a little early or late.
const kMinArrivalGapMs = kPacketGapMs / 2;

// A stand-in debug server on 127.0.0.1 at a port the operating system gives. It calls
// answer(socket, requests) once `expected` request lines have arrived on one connection.
async function startStandIn(t, expected, answer) {
    const sockets = [];
    const server = net.createServer((socket) => {
        sockets.push(socket);
        socket.setNoDelay(true);
        socket.on('error', () => {});
        let buffer = '';
        const requests = [];
        socket.on('data', (data) => {
            buffer += data.toString();
            const lines = buffer.split('\n');
            buffer = lines.pop();
            requests.push(...lines.filter(line => line.trim()).map(line => JSON.parse(line)));
            if (requests.length === expected) answer(socket, requests);
        });
    });
    await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
    t.after(() => {
        for (const socket of sockets) socket.destroy();
        return new Promise(resolve => server.close(resolve));
    });
    return { port: server.address().port, sockets };
}

function replyLine(request, result) {
    return JSON.stringify({ id: request.id, ok: true, result }) + '\n';
}

test('replies return in request order with their send and receive times', async (t) => {
    const standIn = await startStandIn(t, 3, (socket, requests) => {
        // The server answers out of order, as a deferred handler does.
        for (const request of [...requests].reverse())
            socket.write(replyLine(request, { method: request.method, params: request.params }));
    });
    const before = performance.timeOrigin + performance.now();
    const answers = await makeIpcReads(standIn.port)([
        { method: 'get_render_stats' },
        { method: 'get_gpu_profiler', params: { frames: 4 } },
        { method: 'get_terrain_stats' },
    ]);
    const after = performance.timeOrigin + performance.now();

    assert.equal(standIn.sockets.length, 1);
    assert.deepEqual(answers.map(answer => answer.method), ['get_render_stats', 'get_gpu_profiler', 'get_terrain_stats']);
    assert.deepEqual(answers.map(answer => answer.reply.method), ['get_render_stats', 'get_gpu_profiler', 'get_terrain_stats']);
    assert.deepEqual(answers[1].reply.params, { frames: 4 });
    for (const answer of answers) {
        assert.ok(before <= answer.sentMs && answer.sentMs <= answer.receivedMs && answer.receivedMs <= after);
    }
});

test('a reply split across two packets is read whole', async (t) => {
    const standIn = await startStandIn(t, 1, (socket, [request]) => {
        const bytes = Buffer.from(replyLine(request, { label: 'sky light 20°' }));
        // Split inside the two bytes of the degree sign.
        const split = bytes.indexOf(Buffer.from('°')) + 1;
        socket.write(bytes.subarray(0, split));
        setTimeout(() => socket.write(bytes.subarray(split)), kPacketGapMs);
    });
    const [answer] = await makeIpcReads(standIn.port)([{ method: 'get_render_stats' }]);
    assert.deepEqual(answer.reply, { label: 'sky light 20°' });
});

test('two replies in one packet are both read', async (t) => {
    const standIn = await startStandIn(t, 2, (socket, requests) => {
        socket.write(requests.map(request => replyLine(request, request.method)).join(''));
    });
    const answers = await makeIpcReads(standIn.port)([{ method: 'get_render_stats' }, { method: 'get_gpu_profiler' }]);
    assert.deepEqual(answers.map(answer => answer.reply), ['get_render_stats', 'get_gpu_profiler']);
});

test('each reply keeps the time its own line arrived', async (t) => {
    const standIn = await startStandIn(t, 2, (socket, requests) => {
        socket.write(replyLine(requests[0], 'first'));
        setTimeout(() => socket.write(replyLine(requests[1], 'second')), kPacketGapMs);
    });
    const [first, second] = await makeIpcReads(standIn.port)([{ method: 'get_render_stats' }, { method: 'get_gpu_profiler' }]);
    assert.equal(first.sentMs, second.sentMs);
    assert.ok(second.receivedMs - first.receivedMs >= kMinArrivalGapMs);
});

test('a server that stops answering times out and names the method', async (t) => {
    const standIn = await startStandIn(t, 2, (socket, requests) => {
        socket.write(replyLine(requests[0], 'first'));
    });
    const read = makeIpcReads(standIn.port)([{ method: 'get_render_stats' }, { method: 'get_gpu_profiler' }],
                                            { timeoutMs: kShortTimeoutMs });
    await assert.rejects(read, { message: `IPC timeout after ${kShortTimeoutMs} ms: get_gpu_profiler` });
});

test('a server that closes early is an error that names the method', async (t) => {
    const standIn = await startStandIn(t, 2, (socket, requests) => {
        socket.end(replyLine(requests[0], 'first'));
    });
    const read = makeIpcReads(standIn.port)([{ method: 'get_render_stats' }, { method: 'get_gpu_profiler' }]);
    await assert.rejects(read, { message: 'IPC closed without response to get_gpu_profiler' });
});

test('a reply to no request of the read is an error', async (t) => {
    const standIn = await startStandIn(t, 1, (socket) => {
        socket.write(JSON.stringify({ id: 'other', ok: true, result: {} }) + '\n');
    });
    const read = makeIpcReads(standIn.port)([{ method: 'get_render_stats' }], { timeoutMs: kShortTimeoutMs });
    await assert.rejects(read, { message: /^IPC reply to no pending request/ });
});

test('an empty read is refused', async () => {
    await assert.rejects(makeIpcReads(1)([]), { message: /non-empty array/ });
    await assert.rejects(makeIpcReads(1)([null]), { message: /non-empty array/ });
    await assert.rejects(makeIpcReads(1)(['get_render_stats']), { message: /non-empty array/ });
});

test('the single request returns the result, and a refusal as an error value', async (t) => {
    const standIn = await startStandIn(t, 1, (socket, [request]) => {
        const refused = request.method === 'set_component';
        socket.write(refused ? JSON.stringify({ id: request.id, ok: false, error: 'No entity' }) + '\n'
                             : replyLine(request, { fps: 60 }));
    });
    const ipc = makeIpc(standIn.port);
    assert.deepEqual(await ipc('get_render_stats'), { fps: 60 });
    const refusal = await ipc('set_component');
    assert.equal(refusal.error, 'No entity');
    assert.equal(refusal.raw.ok, false);
});
