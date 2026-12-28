# MCP and CLI gates

Node test scripts that guard the agent tool surface — the MCP server and the `ge`
CLI in `mcp/`, and the editor debug-server handlers they talk to. They read
sources as text or drive the CLI against a faked editor, so none of them needs a
built editor, a GPU, or a specific vendor of graphics hardware.

Each is registered as a ctest in the root `CMakeLists.txt` under `BUILD_TESTING`,
and each is runnable on its own with `node Tests/Mcp/<script>` from the repo root.
Exit 0 means the gate held, 1 means it caught something, 2 means the gate itself
could not run.

| Script | ctest name | What it fails on |
|---|---|---|
| `ipc-method-drift.mjs` | `EditorIpcMethodDrift` | A `RegisterHandler()` in `Apps/Editor/Source/DebugServer` that is neither exposed as a tool in `mcp/src/tools` nor listed in `mcp/ipc-method-coverage.json` with a reason for staying raw-only. Also catches stale and redundant entries in that list, and a comment block above a registration that opens with another method's name (`list_debug_methods` shows that block as the method's doc). |
| `mcp-editor-endpoint-check.mjs` | `McpEditorEndpointReport` | An answer that does not name which editor produced it. Several editors run at once, so a call that lands on the wrong one returns plausible data; every answer, including a refusal, must report the endpoint taken from the live socket. |
| `instrument-summaries-check.mjs` | `McpInstrumentSummaries` | A capture tool that sends its image inline by default or drops the record line, `get_log` adding client-side defaults, dropping its cursor or losing the `next` call its reply ends with, a gtest or build summary that loses the counts or the first lines, a run with no test reported as passed, `run_tests` losing a suite's registered arguments, working directory or environment, or passing gtest flags to a registration that is not a gtest suite, the registered environment not reaching the process, and a tool description or CLI overview without the guidance on summaries and `get_log`. |
| `rgp-capture-check.mjs` | `McpRgpCaptureGate` | The Radeon GPU Profiler flow attempting a capture on non-AMD hardware, refusing without naming what it found, or reporting a stale `.rgp` file as a fresh capture. |
| `send-key-digits-check.mjs` | `McpSendKeyDigits` | `ge send_key --key 8` sending the raw key code 8 instead of the digit key, a raw key code from 32 to 348 no longer sent as given, or `--key 12` or `--key 349` sent to the editor instead of refused with the fix. |
| `sea-node-binary-check.mjs` | `McpSeaNodeBinary` | `build-sea.mjs` copying a universal (multi-architecture) macOS node unchanged, which postject refuses because the file holds the SEA fuse once per slice, or changing a single-architecture node while it copies it, or a node with a shared libnode not refused. macOS only. |
| `batch-stdin-check.mjs` | `McpBatchStdin` | `ge batch < requests.ndjson` not ending with its own exit code (0 when the editor answers every request, 3 when no editor listens), or `ge batch --help` connecting to an editor instead of printing the batch help. |
| `help-installs-nothing-check.mjs` | `McpHelpInstallsNothing` | A help call of `mcp/ge.mjs` (`--help`, `-h`, `help`, `<tool> --help`, or no arguments) that runs npm in a checkout without the packages, changes that checkout or does not name the install, or a command that no longer installs them. npm is a stand-in, so the check needs no network. |
| `shutdown-editor-probe-check.mjs` | `McpShutdownEditorProbe` | `probeEditorProcess` collapsing a process-lookup timeout or error into "not an Editor", `freeDebugPort` refusing a live editor without retrying with a longer timeout or falling back to `get_editor_state` with a matching `pid`, accepting a `get_editor_state` reply without a matching `pid`, or an unverified refusal claiming the holder is not an Editor. |

`ipc-method-drift.mjs` needs no build, and takes
`--list` to print every debug-server method with how it is reached.

The harness gates spawn the CLI through `mcp/ge.mjs`, which rebuilds
`mcp/dist` when it is stale — that first build is why their ctest timeout is
generous.
