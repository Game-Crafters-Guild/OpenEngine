// shutdown_editor and launch_editor guard the target debug port before sending IPC shutdown
// or force-killing its holder. Process inspection separates a confirmed non-editor from an
// unknown probe, retries with a longer timeout, and falls back to get_editor_state with a matching pid.
//
// Fake TCP servers stand in for the editor and for non-editor listeners; no editor binary.
// Runs the built server modules (mcp/dist), which ge.mjs brings up to date first.
//
// Exit 0 = every arm held; 1 = a failure; 2 = the harness could not run.
//
//   node Tests/Mcp/shutdown-editor-probe-check.mjs

import { spawn, spawnSync } from 'node:child_process';
import fs from 'node:fs';
import net from 'node:net';
import path from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';

const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..', '..');
const geEntry = path.join(repoRoot, 'mcp', 'ge.mjs');
const dist = path.join(repoRoot, 'mcp', 'dist');

const prebuild = spawnSync(process.execPath, [geEntry, '--help'],
                           { cwd: repoRoot, stdio: ['ignore', 'ignore', 'inherit'] });
if (prebuild.status !== 0 || !fs.existsSync(path.join(dist, 'build', 'debug-port.js'))) {
    console.error(`could not build ${dist} (ge.mjs exit ${prebuild.status})`);
    process.exit(2);
}

const failures = [];
function check(label, condition, detail) {
    if (!condition) failures.push(`${label}\n    ${detail}`);
}

const openServers = [];

/** Starts a TCP server on localhost; tracks it for guaranteed cleanup. */
function listenServer(onConnection) {
    return new Promise((resolve, reject) => {
        const sockets = new Set();
        const server = net.createServer((socket) => {
            sockets.add(socket);
            socket.on('close', () => sockets.delete(socket));
            socket.on('error', () => { /* the client hangs up between arms */ });
            onConnection(socket, server, sockets);
        });
        server.on('error', reject);
        server.listen(0, '127.0.0.1', () => {
            const handle = {
                server,
                port: server.address().port,
                close() {
                    for (const socket of sockets) socket.destroy();
                    server.close();
                },
            };
            openServers.push(handle);
            resolve(handle);
        });
    });
}

/** Realistic get_editor_state payload matching Apps/Editor/Source/DebugServer/DebugHandlers.cpp. */
function editorStatePayload(extra = {}) {
    return {
        buildCommit: 'abc1234',
        playMode: 'editing',
        scenePath: 'scenes/main.scene',
        sceneDirty: false,
        windowCount: 1,
        entityCount: 42,
        session: {
            label: null,
            worktreePath: '/repo',
            worktreeName: 'GameEngine',
            branchAtLaunch: 'main',
            buildConfig: 'DebugFast',
        },
        ...extra,
    };
}

/** Fake editor speaking line-delimited JSON; closes its listener on shutdown unless ignoreShutdown is set. */
async function startFakeEditor({ statePayload = editorStatePayload(), ignoreShutdown = false } = {}) {
    const received = [];
    let connections = 0;
    const handle = await listenServer((socket, server, sockets) => {
        connections++;
        let buffer = '';
        socket.on('data', (chunk) => {
            buffer += chunk.toString();
            const lines = buffer.split('\n');
            buffer = lines.pop() ?? '';
            for (const line of lines) {
                if (!line.trim()) continue;
                const request = JSON.parse(line);
                received.push(request);
                if (request.method === 'get_editor_state') {
                    socket.write(JSON.stringify({ id: request.id, ok: true, result: statePayload }) + '\n');
                } else if (request.method === 'shutdown') {
                    if (ignoreShutdown) {
                        socket.write(JSON.stringify({ id: request.id, ok: false, error: 'busy' }) + '\n');
                    } else {
                        socket.write(JSON.stringify({ id: request.id, ok: true, result: { ok: true } }) + '\n');
                        for (const openSocket of sockets) openSocket.destroy();
                        server.close();
                    }
                } else {
                    socket.write(JSON.stringify({ id: request.id, ok: false, error: `unknown method ${request.method}` }) + '\n');
                }
            }
        });
    });
    return { ...handle, received, connectionCount: () => connections };
}

/** Fake non-editor server that either stays silent or replies with HTTP text. */
async function startNonEditorServer({ replyText = null } = {}) {
    let bytes = 0;
    const handle = await listenServer((socket) => {
        socket.on('data', (chunk) => {
            bytes += chunk.length;
            if (replyText !== null) {
                socket.write(replyText);
                socket.end();
            }
        });
    });
    return { ...handle, bytesReceived: () => bytes };
}

/** Runs `node mcp/ge.mjs ... --json` and returns exit code and parsed JSON envelope. */
function runCliJson(args) {
    return new Promise((resolve, reject) => {
        const child = spawn(process.execPath, [geEntry, ...args, '--json'], {
            cwd: repoRoot,
            env: { ...process.env, GE_CLI_NO_BUILD: '1' },
            stdio: ['ignore', 'pipe', 'pipe'],
        });
        let stdout = '';
        let stderr = '';
        child.stdout.on('data', (chunk) => { stdout += chunk.toString(); });
        child.stderr.on('data', (chunk) => { stderr += chunk.toString(); });
        const timer = setTimeout(() => {
            child.kill();
            reject(new Error(`timed out: ge ${args.join(' ')}`));
        }, 30_000);
        child.on('error', (error) => { clearTimeout(timer); reject(error); });
        child.on('close', (code) => {
            clearTimeout(timer);
            const line = stdout.trim().split('\n').filter(Boolean).pop() ?? '';
            let envelope = null;
            try { envelope = line ? JSON.parse(line) : null; } catch { /* reported below */ }
            resolve({ code, stdout, stderr, envelope });
        });
    });
}

try {
    const processMod = await import(pathToFileURL(path.join(dist, 'build', 'process.js')).href);
    const debugPortMod = await import(pathToFileURL(path.join(dist, 'build', 'debug-port.js')).href);
    const { IpcClient } = await import(pathToFileURL(path.join(dist, 'ipc-client.js')).href);
    const { overrideIpcConfig } = await import(pathToFileURL(path.join(dist, 'config.js')).href);

    const { probeEditorProcess } = processMod;
    const { freeDebugPort } = debugPortMod;

    // Arm 1: probeEditorProcess returns three distinct states across POSIX and Windows.
    check('arm 1: probeEditorProcess is exported', typeof probeEditorProcess === 'function',
          `exports: ${Object.keys(processMod).join(', ')}`);

    if (typeof probeEditorProcess === 'function') {
        const posixCalls = [];
        const posixEditor = await probeEditorProcess(4242, {
            platform: 'darwin',
            timeoutMs: 4321,
            runCommand: async (file, args, options) => {
                posixCalls.push({ file, args, options });
                return { stdout: '/Applications/GameEngine/Editor.app/Contents/MacOS/Editor\n' };
            },
        });
        check('arm 1a: POSIX queries single PID with ps -p <pid> -o comm= and classifies Editor',
              posixEditor.kind === 'editor' && posixEditor.name === 'Editor'
                  && posixCalls[0]?.file === 'ps'
                  && JSON.stringify(posixCalls[0]?.args) === JSON.stringify(['-p', '4242', '-o', 'comm='])
                  && posixCalls[0]?.options?.timeout === 4321,
              JSON.stringify({ posixEditor, posixCalls }));

        const posixOther = await probeEditorProcess(4242, {
            platform: 'linux',
            runCommand: async () => ({ stdout: 'python3\n' }),
        });
        check('arm 1b: POSIX classifies another process as not-editor with its name',
              posixOther.kind === 'not-editor' && posixOther.name === 'python3',
              JSON.stringify(posixOther));

        const posixTimeout = await probeEditorProcess(4242, {
            platform: 'darwin',
            timeoutMs: 5000,
            runCommand: async () => {
                const error = new Error('Command failed: ps -p 4242 -o comm=');
                error.killed = true;
                error.signal = 'SIGTERM';
                throw error;
            },
        });
        check('arm 1c: POSIX timeout returns unknown, never not-editor',
              posixTimeout.kind === 'unknown' && /timed out after 5000ms/.test(posixTimeout.reason),
              JSON.stringify(posixTimeout));

        const posixError = await probeEditorProcess(4242, {
            platform: 'linux',
            runCommand: async () => { throw new Error('spawn ps ENOENT'); },
        });
        check('arm 1d: POSIX spawn error returns unknown with reason',
              posixError.kind === 'unknown' && posixError.reason.includes('ENOENT'),
              JSON.stringify(posixError));

        const posixEmpty = await probeEditorProcess(4242, {
            platform: 'darwin',
            runCommand: async () => ({ stdout: '   \n' }),
        });
        check('arm 1e: POSIX empty output returns unknown',
              posixEmpty.kind === 'unknown', JSON.stringify(posixEmpty));

        const winCalls = [];
        const winEditor = await probeEditorProcess(7777, {
            platform: 'win32',
            timeoutMs: 6000,
            runCommand: async (file, args, options) => {
                winCalls.push({ file, args, options });
                return { stdout: '"Editor.exe","7777","Console","1","450,120 K"\r\n' };
            },
        });
        check('arm 1f: Windows queries single PID with tasklist /FI PID eq <pid> /FO CSV /NH and classifies Editor.exe',
              winEditor.kind === 'editor' && winEditor.name === 'Editor.exe'
                  && /tasklist\.exe$/i.test(winCalls[0]?.file ?? '')
                  && JSON.stringify(winCalls[0]?.args) === JSON.stringify(['/FI', 'PID eq 7777', '/FO', 'CSV', '/NH'])
                  && winCalls[0]?.options?.timeout === 6000,
              JSON.stringify({ winEditor, winCalls }));

        const winOther = await probeEditorProcess(7777, {
            platform: 'win32',
            runCommand: async () => ({ stdout: '"node.exe","7777","Console","1","32,000 K"\r\n' }),
        });
        check('arm 1g: Windows classifies another CSV process as not-editor with its name',
              winOther.kind === 'not-editor' && winOther.name === 'node.exe',
              JSON.stringify(winOther));

        const winNoMatch = await probeEditorProcess(7777, {
            platform: 'win32',
            runCommand: async () => ({ stdout: 'INFO: No tasks are running which match the specified criteria.\r\n' }),
        });
        check('arm 1h: Windows non-CSV info line returns unknown, never not-editor',
              winNoMatch.kind === 'unknown', JSON.stringify(winNoMatch));

        const winTimeout = await probeEditorProcess(7777, {
            platform: 'win32',
            timeoutMs: 5000,
            runCommand: async () => {
                const error = new Error('tasklist timeout');
                error.killed = true;
                error.signal = 'SIGTERM';
                throw error;
            },
        });
        check('arm 1i: Windows timeout returns unknown with timeout reason',
              winTimeout.kind === 'unknown' && /timed out after 5000ms/.test(winTimeout.reason),
              JSON.stringify(winTimeout));
    }

    // Arm 2: first probe returns unknown (timeout), retry with longer timeout confirms Editor.
    {
        const editor = await startFakeEditor({ statePayload: editorStatePayload({ pid: 5001 }) });
        overrideIpcConfig({ host: '127.0.0.1', port: editor.port });
        const recordedTimeouts = [];
        const result = await freeDebugPort({
            port: editor.port,
            findPidListeningOnPort: async () => 5001,
            probeEditorProcess: async (_pid, options) => {
                recordedTimeouts.push(options?.timeoutMs);
                if (recordedTimeouts.length === 1) {
                    return { kind: 'unknown', reason: 'tasklist timed out after 5000ms' };
                }
                return { kind: 'editor', name: 'Editor.exe' };
            },
            isProcessAlive: () => false,
            client: new IpcClient(),
        });
        check('arm 2: retry with a longer timeout confirms Editor and shuts it down',
              result.blocked === undefined
                  && recordedTimeouts.length === 2
                  && typeof recordedTimeouts[0] === 'number'
                  && typeof recordedTimeouts[1] === 'number'
                  && recordedTimeouts[1] > recordedTimeouts[0]
                  && editor.received.some((entry) => entry.method === 'shutdown')
                  && !editor.received.some((entry) => entry.method === 'get_editor_state'),
              JSON.stringify({ result, recordedTimeouts, methods: editor.received.map((entry) => entry.method) }));
    }

    // Arm 3: both process probes return unknown; get_editor_state with matching pid confirms Editor and shuts it down.
    {
        const editor = await startFakeEditor({ statePayload: editorStatePayload({ pid: 5002 }) });
        overrideIpcConfig({ host: '127.0.0.1', port: editor.port });
        let probeCalls = 0;
        const result = await freeDebugPort({
            port: editor.port,
            findPidListeningOnPort: async () => 5002,
            probeEditorProcess: async (_pid, options) => {
                probeCalls++;
                return { kind: 'unknown', reason: `ps timed out after ${options?.timeoutMs}ms` };
            },
            isProcessAlive: () => false,
            client: new IpcClient(),
        });
        check('arm 3: unknown process probe falls back to get_editor_state with matching pid and shuts down Editor',
              result.blocked === undefined
                  && probeCalls === 2
                  && editor.received[0]?.method === 'get_editor_state'
                  && editor.received[1]?.method === 'shutdown'
                  && result.steps.some((step) => step.includes('get_editor_state')),
              JSON.stringify({ result, probeCalls, methods: editor.received.map((entry) => entry.method) }));
    }

    // Arm 3b: both probes return unknown and get_editor_state returns non-editor JSON -> refuse as unverified.
    {
        const impostor = await startFakeEditor({ statePayload: { pid: 5011, status: 'ok' } });
        overrideIpcConfig({ host: '127.0.0.1', port: impostor.port });
        let killCalls = 0;
        const result = await freeDebugPort({
            port: impostor.port,
            findPidListeningOnPort: async () => 5011,
            probeEditorProcess: async () => ({ kind: 'unknown', reason: 'ps timed out after 15000ms' }),
            killPid: async () => { killCalls++; },
            isProcessAlive: () => true,
            client: new IpcClient(),
            ipcProbeTimeoutMs: 500,
        });
        check('arm 3b: non-editor JSON payload from get_editor_state refuses as unverified without shutdown or kill',
              typeof result.blocked === 'string'
                  && result.blocked.includes('Its process could not be identified as an Editor')
                  && result.blocked.includes('so it was not shut down')
                  && !/is not an Editor process/i.test(result.blocked)
                  && !impostor.received.some((entry) => entry.method === 'shutdown')
                  && killCalls === 0,
              JSON.stringify({ result, methods: impostor.received.map((entry) => entry.method), killCalls }));
    }

    // Arm 3c: both probes return unknown and get_editor_state omits pid -> refuse as unverified.
    {
        const missingPid = await startFakeEditor({ statePayload: editorStatePayload() });
        overrideIpcConfig({ host: '127.0.0.1', port: missingPid.port });
        let killCalls = 0;
        const result = await freeDebugPort({
            port: missingPid.port,
            findPidListeningOnPort: async () => 5015,
            probeEditorProcess: async () => ({ kind: 'unknown', reason: 'ps timed out after 15000ms' }),
            killPid: async () => { killCalls++; },
            isProcessAlive: () => true,
            client: new IpcClient(),
            ipcProbeTimeoutMs: 500,
        });
        check('arm 3c: get_editor_state reply without pid refuses as unverified without shutdown or kill',
              typeof result.blocked === 'string'
                  && result.blocked.includes('Its process could not be identified as an Editor')
                  && result.blocked.includes('pid')
                  && result.blocked.includes('so it was not shut down')
                  && !/is not an Editor process/i.test(result.blocked)
                  && !missingPid.received.some((entry) => entry.method === 'shutdown')
                  && killCalls === 0,
              JSON.stringify({ result, methods: missingPid.received.map((entry) => entry.method), killCalls }));
    }

    // Arm 4: both probes return unknown and get_editor_state reports a different PID -> refuse as unverified.
    {
        const editor = await startFakeEditor({ statePayload: editorStatePayload({ pid: 9999 }) });
        overrideIpcConfig({ host: '127.0.0.1', port: editor.port });
        let killCalls = 0;
        const result = await freeDebugPort({
            port: editor.port,
            findPidListeningOnPort: async () => 5003,
            probeEditorProcess: async () => ({ kind: 'unknown', reason: 'ps timed out after 15000ms' }),
            killPid: async () => { killCalls++; },
            isProcessAlive: () => true,
            client: new IpcClient(),
            ipcProbeTimeoutMs: 500,
        });
        check('arm 4: mismatched PID from get_editor_state refuses as unverified without shutdown or kill',
              typeof result.blocked === 'string'
                  && result.blocked.includes('Its process could not be identified as an Editor')
                  && result.blocked.includes('so it was not shut down')
                  && !/is not an Editor process/i.test(result.blocked)
                  && result.blocked.includes('9999')
                  && !editor.received.some((entry) => entry.method === 'shutdown')
                  && killCalls === 0,
              JSON.stringify({ result, methods: editor.received.map((entry) => entry.method), killCalls }));
    }

    // Arm 5: both probes return unknown and port holds a silent non-editor -> refuse as unverified.
    {
        const nonEditor = await startNonEditorServer();
        overrideIpcConfig({ host: '127.0.0.1', port: nonEditor.port });
        let killCalls = 0;
        const result = await freeDebugPort({
            port: nonEditor.port,
            findPidListeningOnPort: async () => 5004,
            probeEditorProcess: async () => ({ kind: 'unknown', reason: 'ps timed out after 15000ms' }),
            killPid: async () => { killCalls++; },
            isProcessAlive: () => true,
            client: new IpcClient(),
            ipcProbeTimeoutMs: 250,
        });
        check('arm 5: unknown probe + unresponsive debug port states identity could not be verified (distinct from not-editor)',
              typeof result.blocked === 'string'
                  && result.blocked.startsWith(`Port ${nonEditor.port} is held by PID 5004. Its process could not be identified as an Editor (`)
                  && result.blocked.includes('), so it was not shut down. Free the port, or set GE_EDITOR_DEBUG_PORT to use a different port.')
                  && !/is not an Editor process/i.test(result.blocked)
                  && result.blocked.includes('ps timed out after 15000ms')
                  && result.blocked.includes('get_editor_state')
                  && killCalls === 0,
              JSON.stringify({ result, killCalls }));
    }

    // Arm 6: confirmed non-editor -> immediate refusal naming the process, no retry, no IPC request.
    {
        const nonEditor = await startNonEditorServer({ replyText: 'HTTP/1.1 400 Bad Request\r\n\r\n' });
        overrideIpcConfig({ host: '127.0.0.1', port: nonEditor.port });
        let probeCalls = 0;
        let killCalls = 0;
        let ipcConnectCalls = 0;
        const realClient = new IpcClient();
        const trackedClient = {
            get isConnected() { return realClient.isConnected; },
            connect: async () => { ipcConnectCalls++; return realClient.connect(); },
            request: (method, params, timeoutMs) => realClient.request(method, params, timeoutMs),
            disconnect: () => realClient.disconnect(),
        };
        const result = await freeDebugPort({
            port: nonEditor.port,
            findPidListeningOnPort: async () => 5005,
            probeEditorProcess: async () => {
                probeCalls++;
                return { kind: 'not-editor', name: 'python3' };
            },
            killPid: async () => { killCalls++; },
            isProcessAlive: () => true,
            client: trackedClient,
        });
        check('arm 6: confirmed non-editor refuses immediately without retry, IPC probe, or kill',
              typeof result.blocked === 'string'
                  && /is not an Editor process/.test(result.blocked)
                  && result.blocked.includes('python3')
                  && probeCalls === 1
                  && ipcConnectCalls === 0
                  && nonEditor.bytesReceived() === 0
                  && killCalls === 0,
              JSON.stringify({ result, probeCalls, ipcConnectCalls, bytes: nonEditor.bytesReceived(), killCalls }));
    }

    // Arm 7: confirmed editor -> direct IPC shutdown with no extra get_editor_state probe.
    {
        const editor = await startFakeEditor({ statePayload: editorStatePayload({ pid: 5006 }) });
        overrideIpcConfig({ host: '127.0.0.1', port: editor.port });
        let probeCalls = 0;
        const result = await freeDebugPort({
            port: editor.port,
            findPidListeningOnPort: async () => 5006,
            probeEditorProcess: async () => {
                probeCalls++;
                return { kind: 'editor', name: 'Editor' };
            },
            isProcessAlive: () => false,
            client: new IpcClient(),
        });
        check('arm 7: confirmed editor shuts down directly on first probe',
              result.blocked === undefined
                  && probeCalls === 1
                  && JSON.stringify(editor.received.map((entry) => entry.method)) === JSON.stringify(['shutdown']),
              JSON.stringify({ result, probeCalls, methods: editor.received.map((entry) => entry.method) }));
    }

    // Arm 8: force-kill path (IPC shutdown ignored, port stays open).
    {
        // 8a: re-check returns unknown twice and port does not confirm -> refuse kill as unverified.
        const hung = await startNonEditorServer();
        overrideIpcConfig({ host: '127.0.0.1', port: hung.port });
        let probeCount = 0;
        let killCalls = 0;
        const unverified = await freeDebugPort({
            port: hung.port,
            findPidListeningOnPort: async () => 5007,
            probeEditorProcess: async () => {
                probeCount++;
                // Confirmed before shutdown; fails on the pre-kill re-check.
                if (probeCount === 1) return { kind: 'editor', name: 'Editor' };
                return { kind: 'unknown', reason: 'ps timed out after 15000ms' };
            },
            killPid: async () => { killCalls++; },
            isProcessAlive: () => true,
            client: new IpcClient(),
            ipcProbeTimeoutMs: 200,
            shutdownTimeoutMs: 200,
            shutdownWaitMs: 150,
            killWaitMs: 150,
        });
        check('arm 8a: force-kill path refuses as unverified when pre-kill probe and IPC fallback fail',
              typeof unverified.blocked === 'string'
                  && unverified.blocked.includes('Its process could not be identified as an Editor')
                  && unverified.blocked.includes('so it was not killed')
                  && !/is not an Editor process/i.test(unverified.blocked)
                  && killCalls === 0,
              JSON.stringify({ unverified, killCalls }));

        // 8b: re-check returns not-editor -> refuses kill naming the process.
        const rebound = await startFakeEditor({ ignoreShutdown: true });
        overrideIpcConfig({ host: '127.0.0.1', port: rebound.port });
        let reboundProbe = 0;
        let reboundKills = 0;
        const refusedKill = await freeDebugPort({
            port: rebound.port,
            findPidListeningOnPort: async () => 5010,
            probeEditorProcess: async () => {
                reboundProbe++;
                if (reboundProbe === 1) return { kind: 'editor', name: 'Editor' };
                return { kind: 'not-editor', name: 'postgres' };
            },
            killPid: async () => { reboundKills++; },
            isProcessAlive: () => true,
            client: new IpcClient(),
            shutdownTimeoutMs: 200,
            shutdownWaitMs: 150,
        });
        check('arm 8b: force-kill path refuses confirmed non-editor without killing',
              typeof refusedKill.blocked === 'string'
                  && /is not an Editor process/.test(refusedKill.blocked)
                  && refusedKill.blocked.includes('postgres')
                  && reboundKills === 0,
              JSON.stringify({ refusedKill, reboundKills }));

        // 8c: re-check returns unknown once then editor on retry -> force-kills holder and releases port.
        const wedged = await startFakeEditor({ ignoreShutdown: true });
        overrideIpcConfig({ host: '127.0.0.1', port: wedged.port });
        let wedgedProbe = 0;
        const killedPids = [];
        const killed = await freeDebugPort({
            port: wedged.port,
            findPidListeningOnPort: async () => 5008,
            probeEditorProcess: async () => {
                wedgedProbe++;
                if (wedgedProbe === 2) return { kind: 'unknown', reason: 'ps timed out after 5000ms' };
                return { kind: 'editor', name: 'Editor' };
            },
            killPid: async (targetPid) => {
                killedPids.push(targetPid);
                wedged.close();
            },
            isProcessAlive: () => false,
            client: new IpcClient(),
            shutdownTimeoutMs: 200,
            shutdownWaitMs: 150,
            killWaitMs: 500,
        });
        check('arm 8c: force-kill path retries unknown pre-kill probe and kills confirmed Editor',
              killed.blocked === undefined
                  && JSON.stringify(killedPids) === JSON.stringify([5008]),
              JSON.stringify({ killed, killedPids, wedgedProbe }));

        // 8d: re-check returns unknown twice; IPC get_editor_state with matching pid confirms kill.
        const ipcKillTarget = await startFakeEditor({
            statePayload: editorStatePayload({ pid: 5012 }),
            ignoreShutdown: true,
        });
        overrideIpcConfig({ host: '127.0.0.1', port: ipcKillTarget.port });
        let ipcKillProbes = 0;
        const ipcKilledPids = [];
        const ipcKillResult = await freeDebugPort({
            port: ipcKillTarget.port,
            findPidListeningOnPort: async () => 5012,
            probeEditorProcess: async () => {
                ipcKillProbes++;
                if (ipcKillProbes === 1) return { kind: 'editor', name: 'Editor' };
                return { kind: 'unknown', reason: 'ps timed out after 15000ms' };
            },
            killPid: async (targetPid) => {
                ipcKilledPids.push(targetPid);
                ipcKillTarget.close();
            },
            isProcessAlive: () => false,
            client: new IpcClient(),
            ipcProbeTimeoutMs: 500,
            shutdownTimeoutMs: 200,
            shutdownWaitMs: 150,
            killWaitMs: 500,
        });
        check('arm 8d: force-kill path kills holder confirmed via get_editor_state with matching pid',
              ipcKillResult.blocked === undefined
                  && ipcKillProbes === 3
                  && JSON.stringify(ipcKilledPids) === JSON.stringify([5012])
                  && ipcKillTarget.received.some((entry) => entry.method === 'get_editor_state'),
              JSON.stringify({ ipcKillResult, ipcKillProbes, ipcKilledPids, methods: ipcKillTarget.received.map((entry) => entry.method) }));

        // 8e: re-check returns unknown twice; get_editor_state omits pid -> refuses kill.
        const noPidKillTarget = await startFakeEditor({
            statePayload: editorStatePayload(),
            ignoreShutdown: true,
        });
        overrideIpcConfig({ host: '127.0.0.1', port: noPidKillTarget.port });
        let noPidKillProbes = 0;
        let noPidKillCalls = 0;
        const noPidKillResult = await freeDebugPort({
            port: noPidKillTarget.port,
            findPidListeningOnPort: async () => 5013,
            probeEditorProcess: async () => {
                noPidKillProbes++;
                if (noPidKillProbes === 1) return { kind: 'editor', name: 'Editor' };
                return { kind: 'unknown', reason: 'ps timed out after 15000ms' };
            },
            killPid: async () => { noPidKillCalls++; },
            isProcessAlive: () => true,
            client: new IpcClient(),
            ipcProbeTimeoutMs: 500,
            shutdownTimeoutMs: 200,
            shutdownWaitMs: 150,
        });
        check('arm 8e: force-kill path refuses when get_editor_state omits pid',
              typeof noPidKillResult.blocked === 'string'
                  && noPidKillResult.blocked.includes('Its process could not be identified as an Editor')
                  && noPidKillResult.blocked.includes('so it was not killed')
                  && noPidKillResult.blocked.includes('pid')
                  && noPidKillCalls === 0,
              JSON.stringify({ noPidKillResult, noPidKillCalls }));

        // 8f: re-check returns unknown twice; get_editor_state reports mismatched pid -> refuses kill.
        const wrongPidKillTarget = await startFakeEditor({
            statePayload: editorStatePayload({ pid: 9998 }),
            ignoreShutdown: true,
        });
        overrideIpcConfig({ host: '127.0.0.1', port: wrongPidKillTarget.port });
        let wrongPidKillProbes = 0;
        let wrongPidKillCalls = 0;
        const wrongPidKillResult = await freeDebugPort({
            port: wrongPidKillTarget.port,
            findPidListeningOnPort: async () => 5014,
            probeEditorProcess: async () => {
                wrongPidKillProbes++;
                if (wrongPidKillProbes === 1) return { kind: 'editor', name: 'Editor' };
                return { kind: 'unknown', reason: 'ps timed out after 15000ms' };
            },
            killPid: async () => { wrongPidKillCalls++; },
            isProcessAlive: () => true,
            client: new IpcClient(),
            ipcProbeTimeoutMs: 500,
            shutdownTimeoutMs: 200,
            shutdownWaitMs: 150,
        });
        check('arm 8f: force-kill path refuses when get_editor_state reports a mismatched pid',
              typeof wrongPidKillResult.blocked === 'string'
                  && wrongPidKillResult.blocked.includes('Its process could not be identified as an Editor')
                  && wrongPidKillResult.blocked.includes('so it was not killed')
                  && wrongPidKillResult.blocked.includes('9998')
                  && wrongPidKillCalls === 0,
              JSON.stringify({ wrongPidKillResult, wrongPidKillCalls }));
    }

    // Arm 9: process exits while probe runs -> port freed cleanly without retry or refusal.
    {
        let listeningCalls = 0;
        let probeCalls = 0;
        const result = await freeDebugPort({
            port: 19999,
            isPortListening: async () => {
                listeningCalls++;
                return listeningCalls === 1;
            },
            findPidListeningOnPort: async () => 5009,
            probeEditorProcess: async () => {
                probeCalls++;
                return { kind: 'unknown', reason: 'ps failed: process exited' };
            },
            isProcessAlive: () => false,
        });
        check('arm 9: port freed during unknown probe exits cleanly without retry or refusal',
              result.blocked === undefined && probeCalls === 1,
              JSON.stringify({ result, probeCalls, listeningCalls }));
    }

    // Arm 10: end-to-end CLI check against a real local listener owned by this node process.
    // Omit pid in the reply so even if both process-name probes time out on a busy machine,
    // the fallback still refuses instead of confirming this node process as an Editor.
    {
        const nodeListener = await startFakeEditor({ statePayload: editorStatePayload() });
        const cli = await runCliJson(['shutdown_editor', '--port', String(nodeListener.port)]);
        const errorText = String(cli.envelope?.error ?? cli.stdout);
        check('arm 10: live CLI shutdown_editor identifies this node process as not-editor and never sends shutdown',
              cli.code !== 0
                  && cli.envelope?.ok === false
                  && /is not an Editor process/.test(errorText)
                  && /node/i.test(errorText)
                  && nodeListener.received.length === 0,
              JSON.stringify({ code: cli.code, envelope: cli.envelope, received: nodeListener.received }));
    }
} catch (error) {
    console.error(`harness error: ${error?.stack ?? error}`);
    for (const handle of openServers) handle.close();
    process.exit(2);
}

for (const handle of openServers) handle.close();

if (failures.length > 0) {
    console.error(`FAIL — ${failures.length} arm(s) failed:\n  ${failures.join('\n  ')}`);
    process.exit(1);
}

console.log('PASS — shutdown_editor separates non-editor from unknown process probes, retries with a longer timeout, and falls back to get_editor_state with a matching pid.');
process.exit(0);
