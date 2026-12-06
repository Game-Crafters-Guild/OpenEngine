import { execFile, spawn } from "child_process";
import * as fs from "fs";
import * as net from "net";
import * as path from "path";
import { promisify } from "util";

const execFileAsync = promisify(execFile);

export const kEditorProbeTimeoutMs = 5_000;
export const kEditorProbeRetryTimeoutMs = 15_000;
const kPortLookupTimeoutMs = 10_000;
const kNetstatMaxBufferBytes = 10 * 1024 * 1024;

export type EditorProcessProbe =
  | { kind: "editor"; name: string }
  | { kind: "not-editor"; name: string }
  | { kind: "unknown"; reason: string };

export type ProcessCommandRunner = (
  file: string,
  args: string[],
  options: { timeout: number },
) => Promise<{ stdout: string }>;

export interface ProbeEditorProcessOptions {
  timeoutMs?: number;
  platform?: NodeJS.Platform;
  runCommand?: ProcessCommandRunner;
}

// System32 tool by absolute path — the MCP host's PATH is not guaranteed.
export function system32(tool: string): string {
  return path.join(process.env.SystemRoot ?? "C:\\Windows", "System32", tool);
}

// True if something is listening on the local TCP port. A connect probe is
// locale-invariant and needs no subprocess, unlike parsing netstat output.
export function isPortListening(port: number): Promise<boolean> {
  return new Promise((resolve) => {
    const probe = net.createConnection({ port, host: "127.0.0.1" });
    probe.setTimeout(1000);
    probe.on("connect", () => { probe.destroy(); resolve(true); });
    probe.on("timeout", () => { probe.destroy(); resolve(true); }); // listening but slow to accept
    probe.on("error", () => resolve(false));
  });
}

// Find the PID listening on a local TCP port, or null if it can't be resolved
// (tool missing, timed out, or localized netstat output that doesn't match) —
// callers must NOT treat null as "port free"; use isPortListening for that.
export async function findPidListeningOnPort(port: number, timeoutMs = kPortLookupTimeoutMs): Promise<number | null> {
  try {
    if (process.platform === "win32") {
      const { stdout } = await execFileAsync(system32("netstat.exe"), ["-ano", "-p", "TCP"],
        { timeout: timeoutMs, maxBuffer: kNetstatMaxBufferBytes });
      for (const line of stdout.split("\n")) {
        // "LISTENING" is not localized-proof; on a non-English Windows this
        // can fail to match — callers handle null by refusing, not killing.
        const match = line.match(/TCP\s+\S+:(\d+)\s+\S+\s+LISTENING\s+(\d+)/i);
        if (match && Number(match[1]) === port) return Number(match[2]);
      }
    } else {
      // -n -P skip DNS and service-name lookups so lsof stays fast under load.
      const { stdout } = await execFileAsync("lsof", ["-n", "-P", "-ti", `tcp:${port}`, "-sTCP:LISTEN"],
        { timeout: timeoutMs });
      const pid = parseInt(stdout.trim().split("\n")[0], 10);
      if (!isNaN(pid)) return pid;
    }
  } catch { /* unresolvable */ }
  return null;
}

function formatProbeError(tool: string, timeoutMs: number, error: unknown): string {
  const failure = error as { killed?: boolean; signal?: string | null; code?: string | number; message?: string } | null;
  if (failure?.killed || failure?.signal === "SIGTERM" || failure?.code === "ETIMEDOUT") {
    return `${tool} timed out after ${timeoutMs}ms`;
  }
  const detail = String(failure?.message ?? error).split(/\r?\n/)[0].trim();
  return `${tool} failed: ${detail || "unknown error"}`;
}

function parseWindowsTasklistProbe(stdout: string, pid: number): EditorProcessProbe {
  for (const line of stdout.split(/\r?\n/)) {
    const match = line.trim().match(/^"([^"]+)","(\d+)"/);
    if (!match || Number(match[2]) !== pid) continue;
    const name = match[1];
    return /^Editor\.exe$/i.test(name)
      ? { kind: "editor", name }
      : { kind: "not-editor", name };
  }
  return { kind: "unknown", reason: `tasklist returned no entry for PID ${pid}` };
}

function parsePosixPsProbe(stdout: string, pid: number): EditorProcessProbe {
  const firstLine = stdout.trim().split(/\r?\n/)[0]?.trim() ?? "";
  if (!firstLine) {
    return { kind: "unknown", reason: `ps returned no output for PID ${pid}` };
  }
  const name = path.posix.basename(firstLine);
  return name === "Editor"
    ? { kind: "editor", name }
    : { kind: "not-editor", name };
}

// Classify one PID into editor, not-editor, or unknown (timeout or tool error).
// Callers never kill or refuse as non-editor on an unknown probe alone.
export async function probeEditorProcess(
  pid: number,
  options: ProbeEditorProcessOptions = {},
): Promise<EditorProcessProbe> {
  if (!Number.isInteger(pid) || pid <= 0) {
    return { kind: "unknown", reason: `invalid PID ${pid}` };
  }
  const timeoutMs = options.timeoutMs ?? kEditorProbeTimeoutMs;
  const platform = options.platform ?? process.platform;
  const runCommand: ProcessCommandRunner = options.runCommand
    ?? ((file, args, runOptions) => execFileAsync(file, args, runOptions));
  const tool = platform === "win32" ? "tasklist" : "ps";
  try {
    if (platform === "win32") {
      const { stdout } = await runCommand(
        system32("tasklist.exe"),
        ["/FI", `PID eq ${pid}`, "/FO", "CSV", "/NH"],
        { timeout: timeoutMs },
      );
      return parseWindowsTasklistProbe(stdout, pid);
    }
    const { stdout } = await runCommand("ps", ["-p", String(pid), "-o", "comm="], { timeout: timeoutMs });
    return parsePosixPsProbe(stdout, pid);
  } catch (error: unknown) {
    return { kind: "unknown", reason: formatProbeError(tool, timeoutMs, error) };
  }
}

export function isProcessAlive(pid: number): boolean {
  try {
    process.kill(pid, 0);
    return true;
  } catch (error: unknown) {
    return (error as { code?: string } | null)?.code === "EPERM";
  }
}

export async function killPid(pid: number): Promise<void> {
  if (process.platform === "win32") {
    await execFileAsync(system32("taskkill.exe"), ["/PID", String(pid), "/F"], { timeout: 5000 });
  } else {
    process.kill(pid, "SIGKILL");
  }
}

export async function pollUntil(predicate: () => Promise<boolean>, timeoutMs: number, intervalMs = 250): Promise<boolean> {
  const start = Date.now();
  while (Date.now() - start < timeoutMs) {
    if (await predicate()) return true;
    await new Promise(r => setTimeout(r, intervalMs));
  }
  return predicate();
}

// This process's environment with `variables` set over it. Windows names are case
// insensitive, so a registered PATH replaces the inherited Path rather than sitting
// beside it.
function withVariables(variables: Record<string, string>): NodeJS.ProcessEnv {
  const env: NodeJS.ProcessEnv = { ...process.env };
  for (const [name, value] of Object.entries(variables)) {
    if (process.platform === "win32") {
      for (const existing of Object.keys(env)) if (existing.toLowerCase() === name.toLowerCase()) delete env[existing];
    }
    env[name] = value;
  }
  return env;
}

export interface LoggedRun {
  exitCode: number | null;
  timedOut: boolean;
  durationMs: number;
}

/**
 * Runs `command` with its stdout and stderr written to `logPath` and nothing
 * kept in memory: the build and test tools return a summary and the log's path,
 * never the output itself. A run past `timeoutMs` is killed and reported as
 * timed out; the log keeps what it wrote until then. `env` is applied over this
 * process's environment.
 */
export function runToLog(command: string, args: string[],
  options: { cwd: string; logPath: string; timeoutMs: number; env?: Record<string, string> }): Promise<LoggedRun> {
  fs.mkdirSync(path.dirname(options.logPath), { recursive: true });
  const log = fs.openSync(options.logPath, "w");
  const start = Date.now();
  return new Promise((resolve) => {
    let timedOut = false;
    let finished = false;
    const child = spawn(command, args, {
      cwd: options.cwd,
      env: withVariables(options.env ?? {}),
      stdio: ["ignore", log, log],
      windowsHide: true,
    });
    const timer = setTimeout(() => { timedOut = true; child.kill(); }, options.timeoutMs);
    // A failed start reports "error" and may still report "close"; only the first counts.
    const finish = (exitCode: number | null) => {
      if (finished) return;
      finished = true;
      clearTimeout(timer);
      fs.closeSync(log);
      resolve({ exitCode, timedOut, durationMs: Date.now() - start });
    };
    child.on("error", (err) => { fs.writeSync(log, `\n${err.message}\n`); finish(null); });
    child.on("close", (code) => finish(code));
  });
}

/**
 * A file-name-safe local timestamp with milliseconds and this process's id, so two
 * runs of the same tool keep separate logs; names sort in time order within a process.
 */
export function runStamp(): string {
  const now = new Date();
  const pad = (value: number, width = 2) => String(value).padStart(width, "0");
  return `${now.getFullYear()}${pad(now.getMonth() + 1)}${pad(now.getDate())}-${pad(now.getHours())}${pad(now.getMinutes())}${pad(now.getSeconds())}-${pad(now.getMilliseconds(), 3)}-${process.pid}`;
}
