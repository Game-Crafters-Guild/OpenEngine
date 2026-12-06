// The harness's client for the editor debug server on 127.0.0.1: the perf
// bench's client (Tools/Benchmarks/Rendering/perf-bench/ipc.mjs) on PORT. It
// returns the parsed JSON result, always closes the socket and never hangs.
//
// Port defaults to 9999 and follows GE_EDITOR_DEBUG_PORT, the same variable the
// editor reads to pick its listen port — point both at the same value to run
// against an isolated editor instead of the user's session on 9999.

import { makeIpc } from '../../../Tools/Benchmarks/Rendering/perf-bench/ipc.mjs';

export { sleep } from '../../../Tools/Benchmarks/Rendering/perf-bench/ipc.mjs';

export const PORT = Number(process.env.GE_EDITOR_DEBUG_PORT) || 9999;

export const ipc = makeIpc(PORT);
