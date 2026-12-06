// node --test Tools/Benchmarks/Rendering/perf-bench/*.test.mjs
import { test } from 'node:test';
import assert from 'node:assert/strict';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { readPoses, benchPose, benchFlight, flightPose, moveToPose } from './bench-poses.mjs';

const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..', '..', '..', '..');
const forestPoses = path.join(repoRoot, 'Tests', 'Scenes', 'ForestBench', 'Poses.json');

test('every ForestBench layout gives its four poses and two flights', () => {
    const poses = readPoses(forestPoses);
    for (const layout of ['1000', '10000', '100000', '400000']) {
        for (const name of ['inside', 'edge', 'overview', 'away'])
            assert.equal(benchPose(poses, `${layout}/${name}`).position.length, 3);
        for (const name of ['walk', 'over'])
            assert.equal(benchFlight(poses, `${layout}/${name}`).steps, 240);
    }
});

test('a flight starts at its first pose and ends at its last', () => {
    const flight = benchFlight(readPoses(forestPoses), '10000/over');
    assert.deepEqual(flightPose(flight, 0), flight.from);
    assert.deepEqual(flightPose(flight, flight.steps - 1), flight.to);
    assert.equal(flightPose(flight, (flight.steps - 1) / 2).position[0], 0);
});

test('a key that names no entry is refused with the entries the file has', () => {
    const poses = readPoses(forestPoses);
    assert.throws(() => benchPose(poses, '10000/nowhere'), /has no poses entry "nowhere"; it has inside, edge, overview, away/);
    assert.throws(() => benchPose(poses, 'inside'), /want "<layout>\/<name>"/);
});

// A stand-in editor: every call takes one frame, set_camera takes effect on the next frame, and the
// profiler reports the pose of the frame drawn `latency` frames ago.
function fakeEditor(latency) {
    let frame = 0;
    let pose = 'start';
    const drawn = [];
    return async function ipc(method, params) {
        drawn[frame] = pose;
        frame += 1;
        if (method === 'set_camera') pose = params;
        if (method === 'get_render_stats') return { frameCount: frame };
        if (method === 'get_gpu_profiler') return { pose: drawn[Math.max(0, frame - 1 - latency)] };
        return {};
    };
}

test('a read after moveToPose holds a frame drawn at the new pose', async () => {
    const latency = 3;
    const ipc = fakeEditor(latency);
    const pose = benchPose(readPoses(forestPoses), '10000/inside');
    await moveToPose(ipc, pose, latency + 1, { pollMs: 0 });
    assert.deepEqual((await ipc('get_gpu_profiler')).pose, pose);
});
