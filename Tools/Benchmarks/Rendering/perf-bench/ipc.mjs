// Minimal IPC client for the editor debug server. Port-parameterized so a
// bench editor (GE_EDITOR_DEBUG_PORT) can coexist with a dev editor on 9999.
// One connection per call. Always closes the socket and never hangs.

import net from 'node:net';

const HOST = '127.0.0.1';
const DEFAULT_TIMEOUT_MS = 30000;

let nextId = 1;

// Returns the parsed JSON result, or { error, raw } for a refused request.
export function makeIpc(port) {
    return async function ipc(method, params = {}, options = {}) {
        const [answer] = await exchange(port, [{ method, params }], options.timeoutMs ?? DEFAULT_TIMEOUT_MS);
        return answer.reply;
    };
}

// Sends the requests in one write on one connection and resolves with { method, reply, sentMs, receivedMs } per request, in request order.
// sentMs is the time of the write, equal for every entry; receivedMs is the time the reply's last chunk arrived (ms since the Unix epoch).
// The server can run the requests in different frames. A timeout, a close or a bad line rejects the whole read.
export function makeIpcReads(port) {
    return async function ipcReads(requests, options = {}) {
        if (!Array.isArray(requests) || requests.length === 0 || !requests.every(request => typeof request?.method === 'string'))
            throw new Error('ipcReads needs a non-empty array of { method, params }');
        return exchange(port, requests, options.timeoutMs ?? DEFAULT_TIMEOUT_MS);
    };
}

function nowMs() {
    return performance.timeOrigin + performance.now();
}

function replyValue(response) {
    if (response.ok === false || response.error)
        return { error: response.error || response.result?.error || 'unknown error', raw: response };
    return response.result ?? response;
}

// The server can answer out of order (a deferred handler answers frames later), so replies match by id.
// One deadline covers the whole exchange; a timeout or a close names every method still unanswered.
function exchange(port, requests, timeoutMs) {
    const answers = requests.map(({ method }) => ({ method, reply: undefined, sentMs: 0, receivedMs: 0 }));
    const lines = [];
    const pending = new Map();
    requests.forEach(({ method, params = {} }, index) => {
        const id = String(nextId++);
        lines.push(JSON.stringify({ id, method, params }) + '\n');
        pending.set(id, answers[index]);
    });
    const unansweredMethods = () => [...pending.values()].map(answer => answer.method).join(', ');

    return new Promise((resolve, reject) => {
        const connection = net.createConnection({ host: HOST, port });
        connection.setEncoding('utf8');
        let buffer = '';
        let done = false;
        const finish = (error) => {
            if (done) return;
            done = true;
            try { connection.destroy(); } catch {}
            clearTimeout(timer);
            if (error) reject(error); else resolve(answers);
        };
        const timer = setTimeout(() => finish(new Error(`IPC timeout after ${timeoutMs} ms: ${unansweredMethods()}`)), timeoutMs);
        connection.on('connect', () => {
            const sentMs = nowMs();
            for (const answer of answers) answer.sentMs = sentMs;
            connection.write(lines.join(''));
        });
        connection.on('data', (text) => {
            if (!text.includes('\n')) { buffer += text; return; }
            try { buffer = takeReplies(buffer + text, pending, nowMs()); } catch (error) { return finish(error); }
            if (pending.size === 0) finish(null);
        });
        connection.on('error', (error) => finish(new Error(`IPC connection error: ${error.code || error.message}`)));
        connection.on('close', () => finish(new Error(`IPC closed without response to ${unansweredMethods()}`)));
    });
}

// Moves each whole reply line of `text` into its pending answer and returns the partial line that remains.
function takeReplies(text, pending, receivedMs) {
    const received = text.split('\n');
    const rest = received.pop();
    for (const line of received) {
        if (!line.trim()) continue;
        let response;
        try { response = JSON.parse(line); } catch { throw new Error(`Bad JSON from server: ${line}`); }
        const answer = pending.get(String(response.id));
        if (!answer) throw new Error(`IPC reply to no pending request: ${line}`);
        pending.delete(String(response.id));
        answer.reply = replyValue(response);
        answer.receivedMs = receivedMs;
    }
    return rest;
}

export function sleep(ms) { return new Promise(r => setTimeout(r, ms)); }
