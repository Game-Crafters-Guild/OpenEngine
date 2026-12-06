// Camera poses and flights read from a poses file (format: Tests/Scenes/ForestBench/README.md).
// A pose is a set_camera argument { position: [x, y, z], yawDeg, pitchDeg }; a key is
// "<layout>/<name>", for example "10000/inside".

import fs from 'node:fs';

function checkPose(pose, where) {
    const ok = pose && Array.isArray(pose.position) && pose.position.length === 3
        && [...pose.position, pose.yawDeg, pose.pitchDeg].every(Number.isFinite);
    if (!ok) throw new Error(`${where}: want { "position": [x, y, z], "yawDeg": a, "pitchDeg": b }`);
    return { position: [...pose.position], yawDeg: pose.yawDeg, pitchDeg: pose.pitchDeg };
}

function entry(poses, key, group) {
    const slash = key.indexOf('/');
    if (slash < 0) throw new Error(`pose key "${key}": want "<layout>/<name>", for example "10000/inside"`);
    const layoutName = key.slice(0, slash);
    const name = key.slice(slash + 1);
    const layout = poses.layouts?.[layoutName];
    if (!layout) throw new Error(`pose key "${key}": no layout "${layoutName}"; the file has ${Object.keys(poses.layouts ?? {}).join(', ')}`);
    const found = layout[group]?.[name];
    if (!found) throw new Error(`pose key "${key}": layout "${layoutName}" has no ${group} entry "${name}"; it has ${Object.keys(layout[group] ?? {}).join(', ')}`);
    return found;
}

export function readPoses(file) {
    const poses = JSON.parse(fs.readFileSync(file, 'utf8'));
    if (!poses.layouts || typeof poses.layouts !== 'object')
        throw new Error(`${file}: want a "layouts" object`);
    return poses;
}

export function benchPose(poses, key) {
    return checkPose(entry(poses, key, 'poses'), `pose "${key}"`);
}

export function benchFlight(poses, key) {
    const flight = entry(poses, key, 'flights');
    if (!Number.isInteger(flight.steps) || flight.steps < 2)
        throw new Error(`flight "${key}": want "steps" of 2 or more`);
    return { from: checkPose(flight.from, `flight "${key}" from`), to: checkPose(flight.to, `flight "${key}" to`), steps: flight.steps };
}

// The pose at step `step` (0 to steps - 1) of a straight flight: the first step is `from`, the last is `to`.
export function flightPose(flight, step) {
    const t = step / (flight.steps - 1);
    const lerp = (a, b) => a + (b - a) * t;
    return {
        position: flight.from.position.map((value, axis) => lerp(value, flight.to.position[axis])),
        yawDeg: lerp(flight.from.yawDeg, flight.to.yawDeg),
        pitchDeg: lerp(flight.from.pitchDeg, flight.to.pitchDeg),
    };
}

// Sets the scene camera to `pose`, then returns once the editor has drawn `frames` more frames
// (get_render_stats frameCount). set_camera replies before a frame is drawn, and the profiler reports
// a frame some frames late, so a read right after set_camera can hold a frame of the previous pose.
export async function moveToPose(ipc, pose, frames, { pollMs = 5, timeoutMs = 30000 } = {}) {
    const moved = await ipc('set_camera', pose);
    if (moved?.error) throw new Error(`set_camera failed: ${moved.error}`);
    const start = await ipc('get_render_stats');
    if (!Number.isFinite(start?.frameCount)) throw new Error('get_render_stats has no frameCount');
    const target = start.frameCount + frames;
    const deadline = Date.now() + timeoutMs;
    for (;;) {
        const stats = await ipc('get_render_stats');
        if (stats?.frameCount >= target) return stats.frameCount;
        if (Date.now() > deadline) throw new Error(`frame ${target} not drawn within ${timeoutMs} ms`);
        await new Promise(resolve => setTimeout(resolve, pollMs));
    }
}
