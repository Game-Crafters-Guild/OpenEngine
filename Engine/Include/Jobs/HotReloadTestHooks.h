#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <vector>


namespace GameEngine {
class IHotReloadTransport;

// Test-only seam for CompileServerCompiler to inject a custom transport factory.
// Production code should not set this; tests may set/unset around pipeline execution.
using CompileServerTransportFactory = std::function<std::unique_ptr<IHotReloadTransport>(const std::string& pipeName)>;

// Set a factory used by CompileServerCompiler when creating its transport. Pass nullptr to clear.
void SetCompileServerTransportFactoryForTests(CompileServerTransportFactory factory);

// Test-only seam: stands in for the CompileServerHost processes of every pipe. IsListening replaces
// the client's connect probe and Launch its host launch; both get the pipe name. While Launch is set,
// a client with an injected transport also launches and waits for hosts. Pass {} to clear.
struct CompileServerHostFakeForTests
{
    std::function<bool(const std::string& pipeNameUtf8)> IsListening;
    std::function<bool(const std::string& pipeNameUtf8)> Launch;
};
void SetCompileServerHostFakeForTests(CompileServerHostFakeForTests fake);

// Test-only: the longest a compile request waits for its reply while its host runs (CompileReplyLimit).
// Pass 0 to restore the engine's limit.
void SetCompileReplyLimitForTests(std::chrono::milliseconds limit);

// Retrieve the currently-set factory (may be empty).

// Optional incremental compile hook: provide a set of changed files for the next server compile
void SetChangedFilesForNextCompile(const std::vector<std::string>& pathsUtf8);
// Retrieves and clears the pending changed files (single-consumer semantics)
std::vector<std::string> TakeChangedFilesForNextCompile();

// Test-only callback to observe the JSON request built for CompileServer
void SetOnCompileServerJsonBuiltForTests(std::function<void(const std::string&)> callback);

// Test-only: the kill-on-close job object every launched CompileServerHost
// is assigned to on Windows. Returns the raw HANDLE as void*, or nullptr
// when job creation failed or on non-Windows platforms.
void* GetCompileServerHostJobHandleForTests();
// Debug-only: record which default compiler was chosen last
void ResetLastDefaultCompilerSelection();
bool WasLastDefaultCompilerServer();


CompileServerTransportFactory GetCompileServerTransportFactoryForTests();

} // namespace GameEngine

