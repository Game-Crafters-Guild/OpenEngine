#pragma once

namespace GameEngine::Platform
{

/// True when a debugger is attached to this process. Windows asks the system, macOS reads the traced flag of
/// the process, and Linux reads TracerPid in /proc/self/status. Always false on the web.
bool IsDebuggerAttached();

/// Stops the process in the attached debugger, which can continue it. Call it only when IsDebuggerAttached() is
/// true: without a debugger, the trap ends the process. No effect on the web.
void BreakIntoDebugger();

} // namespace GameEngine::Platform
