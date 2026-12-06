import { ipcConfig } from "../config.js";
import type { IpcClient } from "../ipc-client.js";
import { ipc } from "../ipc-singleton.js";
import {
  type EditorProcessProbe,
  findPidListeningOnPort,
  isPortListening,
  isProcessAlive,
  kEditorProbeRetryTimeoutMs,
  kEditorProbeTimeoutMs,
  killPid,
  pollUntil,
  probeEditorProcess,
  type ProbeEditorProcessOptions,
} from "./process.js";

const kIpcShutdownTimeoutMs = 3_000;
const kIpcProbeTimeoutMs = 3_000;
const kPortReleaseTimeoutMs = 5_000;
const kPostKillReleaseTimeoutMs = 3_000;
const kProcessExitTimeoutMs = 5_000;

type DebugPortClient = Pick<IpcClient, "isConnected" | "connect" | "request" | "disconnect">;

export interface FreeDebugPortDeps {
  port?: number;
  isPortListening?: (port: number) => Promise<boolean>;
  findPidListeningOnPort?: (port: number) => Promise<number | null>;
  probeEditorProcess?: (pid: number, options?: ProbeEditorProcessOptions) => Promise<EditorProcessProbe>;
  isProcessAlive?: (pid: number) => boolean;
  killPid?: (pid: number) => Promise<void>;
  client?: DebugPortClient;
  probeTimeoutMs?: number;
  probeRetryTimeoutMs?: number;
  ipcProbeTimeoutMs?: number;
  shutdownTimeoutMs?: number;
  shutdownWaitMs?: number;
  killWaitMs?: number;
  exitWaitMs?: number;
}

interface ResolvedDebugPortRuntime {
  isPortListening: (port: number) => Promise<boolean>;
  findPidListeningOnPort: (port: number) => Promise<number | null>;
  probeEditorProcess: (pid: number, options?: ProbeEditorProcessOptions) => Promise<EditorProcessProbe>;
  isProcessAlive: (pid: number) => boolean;
  killPid: (pid: number) => Promise<void>;
  client: DebugPortClient;
  probeTimeoutMs: number;
  probeRetryTimeoutMs: number;
  ipcProbeTimeoutMs: number;
  shutdownTimeoutMs: number;
  shutdownWaitMs: number;
  killWaitMs: number;
  exitWaitMs: number;
}

type HolderVerification =
  | { status: "editor"; note?: string }
  | { status: "not-editor"; name: string }
  | { status: "port-freed" }
  | { status: "unknown"; reason: string };

function validateEditorStateReply(reply: unknown, expectedPid: number): { ok: true } | { ok: false; reason: string } {
  if (typeof reply !== "object" || reply === null || Array.isArray(reply)) {
    return { ok: false, reason: "reply was not a JSON object" };
  }
  const state = reply as Record<string, unknown>;
  if (typeof state.pid !== "number" || !Number.isInteger(state.pid) || state.pid <= 0) {
    return { ok: false, reason: "reply did not include a positive integer pid" };
  }
  if (state.pid !== expectedPid) {
    return { ok: false, reason: `editor reported PID ${state.pid}, expected ${expectedPid}` };
  }
  const hasEditorFields = typeof state.playMode === "string"
    && ((typeof state.session === "object" && state.session !== null)
      || typeof state.windowCount === "number"
      || typeof state.scenePath === "string");
  return hasEditorFields
    ? { ok: true }
    : { ok: false, reason: "reply did not match Editor get_editor_state fields" };
}

async function probePortWithGetEditorState(
  client: DebugPortClient,
  expectedPid: number,
  timeoutMs: number,
): Promise<{ confirmed: true } | { confirmed: false; reason: string }> {
  try {
    if (!client.isConnected) await client.connect();
    const reply = await client.request("get_editor_state", {}, timeoutMs);
    const verdict = validateEditorStateReply(reply, expectedPid);
    return verdict.ok ? { confirmed: true } : { confirmed: false, reason: verdict.reason };
  } catch (error: unknown) {
    const detail = String((error as { message?: string } | null)?.message ?? error).split(/\r?\n/)[0].trim();
    return { confirmed: false, reason: detail || "no response" };
  } finally {
    client.disconnect();
  }
}

async function verifyEditorHolder(
  port: number,
  pid: number,
  runtime: ResolvedDebugPortRuntime,
): Promise<HolderVerification> {
  const first = await runtime.probeEditorProcess(pid, { timeoutMs: runtime.probeTimeoutMs });
  if (first.kind === "editor") return { status: "editor" };
  if (first.kind === "not-editor") return { status: "not-editor", name: first.name };

  if (!(await runtime.isPortListening(port))) return { status: "port-freed" };

  const retry = await runtime.probeEditorProcess(pid, { timeoutMs: runtime.probeRetryTimeoutMs });
  if (retry.kind === "editor") {
    return { status: "editor", note: `Process check for PID ${pid} needed retry (${first.reason}); confirmed Editor.` };
  }
  if (retry.kind === "not-editor") return { status: "not-editor", name: retry.name };

  if (!(await runtime.isPortListening(port))) return { status: "port-freed" };

  const ipcCheck = await probePortWithGetEditorState(runtime.client, pid, runtime.ipcProbeTimeoutMs);
  if (ipcCheck.confirmed) {
    return {
      status: "editor",
      note: `Process check for PID ${pid} did not complete (${retry.reason}); confirmed Editor PID ${pid} via get_editor_state on port ${port}.`,
    };
  }

  return {
    status: "unknown",
    reason: `process check: ${retry.reason}; get_editor_state probe: ${ipcCheck.reason}`,
  };
}

function formatHolderBlock(
  port: number,
  pid: number,
  verification: Extract<HolderVerification, { status: "not-editor" | "unknown" }>,
  action: "shut down" | "killed",
): string {
  if (verification.status === "not-editor") {
    const verb = action === "shut down" ? "shut it down" : "kill it";
    return `Port ${port} is held by PID ${pid} (${verification.name}), which is not an Editor process — refusing to ${verb}. Set GE_EDITOR_DEBUG_PORT to use a different port.`;
  }
  return `Port ${port} is held by PID ${pid}. Its process could not be identified as an Editor (${verification.reason}), so it was not ${action}. Free the port, or set GE_EDITOR_DEBUG_PORT to use a different port.`;
}

async function waitForProcessExit(pid: number | null, runtime: ResolvedDebugPortRuntime, steps: string[]): Promise<void> {
  // The port drops before teardown finishes flushing logs and AssetDatabase;
  // wait for the process to exit so the next editor does not race on those files.
  if (pid !== null && runtime.isProcessAlive(pid)) {
    const exited = await pollUntil(async () => !runtime.isProcessAlive(pid), runtime.exitWaitMs);
    steps.push(exited ? `Previous editor (PID ${pid}) exited.` : `Previous editor (PID ${pid}) is still shutting down — proceeding anyway.`);
  }
}

// Free the configured debug port: graceful IPC shutdown first, then force-kill if it hangs.
// Editors on other ports are untouched, and non-Editor or unverified holders are never killed.
// This is the single port-scoped shutdown path used by shutdown_editor and launch_editor.
export async function freeDebugPort(deps: FreeDebugPortDeps = {}): Promise<{ steps: string[]; blocked?: string }> {
  // Read at call time — a CLI --port override must be visible here.
  const port = deps.port ?? ipcConfig().port;
  const runtime: ResolvedDebugPortRuntime = {
    isPortListening: deps.isPortListening ?? isPortListening,
    findPidListeningOnPort: deps.findPidListeningOnPort ?? findPidListeningOnPort,
    probeEditorProcess: deps.probeEditorProcess ?? probeEditorProcess,
    isProcessAlive: deps.isProcessAlive ?? isProcessAlive,
    killPid: deps.killPid ?? killPid,
    client: deps.client ?? ipc(),
    probeTimeoutMs: deps.probeTimeoutMs ?? kEditorProbeTimeoutMs,
    probeRetryTimeoutMs: deps.probeRetryTimeoutMs ?? kEditorProbeRetryTimeoutMs,
    ipcProbeTimeoutMs: deps.ipcProbeTimeoutMs ?? kIpcProbeTimeoutMs,
    shutdownTimeoutMs: deps.shutdownTimeoutMs ?? kIpcShutdownTimeoutMs,
    shutdownWaitMs: deps.shutdownWaitMs ?? kPortReleaseTimeoutMs,
    killWaitMs: deps.killWaitMs ?? kPostKillReleaseTimeoutMs,
    exitWaitMs: deps.exitWaitMs ?? kProcessExitTimeoutMs,
  };
  const steps: string[] = [];
  if (!(await runtime.isPortListening(port))) {
    steps.push(`Port ${port} is free.`);
    return { steps };
  }

  // Identify the holder BEFORE speaking any protocol to it or waiting on it.
  const pid = await runtime.findPidListeningOnPort(port);
  if (pid !== null) {
    const verification = await verifyEditorHolder(port, pid, runtime);
    if (verification.status === "port-freed") {
      steps.push(`Port ${port} is free.`);
      await waitForProcessExit(pid, runtime, steps);
      return { steps };
    }
    if (verification.status === "not-editor" || verification.status === "unknown") {
      return { steps, blocked: formatHolderBlock(port, pid, verification, "shut down") };
    }
    if (verification.note) steps.push(verification.note);
  }

  try {
    if (!runtime.client.isConnected) await runtime.client.connect();
    // Short timeout: a hung editor should fall through to the kill path, not
    // stall the launch for the full deferred-readback budget.
    await runtime.client.request("shutdown", {}, runtime.shutdownTimeoutMs);
    steps.push(`Sent IPC shutdown to editor on port ${port}${pid !== null ? ` (PID ${pid})` : ""}.`);
  } catch {
    steps.push(`Editor on port ${port} did not accept IPC shutdown.`);
  } finally {
    runtime.client.disconnect();
  }

  let released = await pollUntil(async () => !(await runtime.isPortListening(port)), runtime.shutdownWaitMs);
  let exitPid = pid;

  if (!released) {
    // Re-resolve the holder — the one we sampled may have exited by now and
    // the port been re-bound; never kill a stale PID.
    const holder = await runtime.findPidListeningOnPort(port);
    if (holder === null) {
      if (!(await runtime.isPortListening(port))) {
        steps.push("Previous editor released the port.");
        await waitForProcessExit(exitPid, runtime, steps);
        return { steps };
      }
      return { steps, blocked: `Port ${port} is still busy but its owner could not be identified (netstat/lsof unavailable, timed out, or unparseable). Free it manually.` };
    }
    exitPid = holder;
    const holderVerification = await verifyEditorHolder(port, holder, runtime);
    if (holderVerification.status === "port-freed") {
      steps.push("Previous editor released the port.");
      await waitForProcessExit(exitPid, runtime, steps);
      return { steps };
    }
    if (holderVerification.status === "not-editor" || holderVerification.status === "unknown") {
      return { steps, blocked: formatHolderBlock(port, holder, holderVerification, "killed") };
    }
    if (holderVerification.note) steps.push(holderVerification.note);
    try {
      await runtime.killPid(holder);
      steps.push(`Force-killed unresponsive editor PID ${holder}.`);
    } catch {
      steps.push(`Failed to kill PID ${holder} (already exited?).`);
    }
    released = await pollUntil(async () => !(await runtime.isPortListening(port)), runtime.killWaitMs);
    if (!released) {
      return { steps, blocked: `Port ${port} is still busy after killing its holder. Free it manually.` };
    }
  } else {
    steps.push("Previous editor released the port.");
  }

  await waitForProcessExit(exitPid, runtime, steps);
  return { steps };
}
