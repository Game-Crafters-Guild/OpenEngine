#include "WebWgslCook.h"

#include "CookWorkers.h"
#include "Engine/Build/CancellableShellProcess.h"
#include "Rendering/Core/Device.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <fstream>
#include <string>
#include <unordered_map>

namespace GameEngine::Tools
{
namespace
{
namespace fs = std::filesystem;

constexpr const char* kPythonFix = "install Python 3 or set GE_PYTHON to its path";

bool WriteTextFile(const fs::path& path, const std::string& text, std::string& outError)
{
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out.is_open())
    {
        outError = "cannot write " + PathToUtf8(path);
        return false;
    }
    out << text;
    return true;
}

bool ReadBytes(const fs::path& path, std::vector<uint8_t>& out, std::string& outError)
{
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open())
    {
        outError = "cannot read " + PathToUtf8(path);
        return false;
    }
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

// One stage through shadercook.py, started by `interpreter`. The stage is inferred from the
// extension, so the scratch file must carry .vert / .frag.
bool CookStage(const WebWgslCookRequest& request, const fs::path& interpreter, const std::string& stageKey,
               const std::string& source, const char* extension,
               std::vector<uint8_t>& outWgsl, std::string& outError)
{
    const std::string stem = request.DebugName + "_" + stageKey;
    const fs::path sourcePath = request.ScratchDir / (stem + extension);
    if (!WriteTextFile(sourcePath, source, outError))
        return false;

    std::vector<std::string> arguments;
    arguments.push_back(PathToUtf8(request.ShaderCookScript));
    arguments.emplace_back("--out-dir");
    arguments.push_back(PathToUtf8(request.ScratchDir));
    for (const std::string& define : request.Defines)
    {
        arguments.emplace_back("-D");
        arguments.push_back(define);
    }
    for (const fs::path& root : request.IncludeRoots)
    {
        arguments.emplace_back("-I");
        arguments.push_back(PathToUtf8(root));
    }
    arguments.push_back(PathToUtf8(sourcePath));

    // RunProcessCaptured spawns the interpreter directly and merges its stderr
    // into the captured output: no shell parses this line, and the chain's
    // rejections (glslc, naga, tint) all arrive on stderr, where a cook failure
    // is only actionable with that text attached.
    const ShellProcessResult run = RunProcessCaptured(PathToUtf8(interpreter), arguments);
    if (run.exitCode != 0)
    {
        // Name the composed source: the chain's diagnostics carry line numbers
        // into a file that only exists in the scratch dir. Name the interpreter
        // too: no output can mean that it did not start, and then the message gives the fix.
        const std::string details =
            run.output.empty() ? std::string("No output. If the interpreter did not start, ") + kPythonFix + "."
                               : run.output;
        outError = "WGSL cook failed for stage '" + stageKey + "' (" + PathToUtf8(sourcePath)
                   + "), interpreter '" + PathToUtf8(interpreter) + "' exit "
                   + std::to_string(run.exitCode) + ":\n" + details;
        return false;
    }
    return ReadBytes(request.ScratchDir / (stem + ".wgsl"), outWgsl, outError);
}

} // namespace

bool CookWebWgslIntoPackage(const WebWgslCookRequest& request, std::string& outError)
{
    const PythonExecutableSearch python = FindPythonExecutable();
    if (python.Executable.empty())
    {
        outError = "Cannot run " + PathToUtf8(request.ShaderCookScript.filename()) + ": " + python.Error;
        return false;
    }

    std::vector<uint8_t> vertexWgsl;
    std::vector<uint8_t> fragmentWgsl;
    if (!CookStage(request, python.Executable, "vs", request.VertexSource, ".vert", vertexWgsl, outError))
        return false;
    if (!CookStage(request, python.Executable, "fs", request.FragmentSource, ".frag", fragmentWgsl, outError))
        return false;

    // SPIR-V: the package is rewritten with its own SPIR-V chunks intact and
    // the freshly cooked WGSL added beside them.
    Rendering::ShaderPackage pkg{};
    if (!Rendering::LoadShaderPkg(request.PackagePath.string(), Rendering::ShaderSourceKind::SpirV,
                                  pkg, &outError))
        return false;

    std::unordered_map<std::string, std::vector<uint8_t>> wgslBytes;
    wgslBytes["vs"] = std::move(vertexWgsl);
    wgslBytes["fs"] = std::move(fragmentWgsl);
    return Rendering::SaveShaderPkg(request.PackagePath, pkg.meta, pkg.stageBytes,
                                    pkg.cacheInfoJson, &outError, wgslBytes);
}

namespace
{
// One request of a batch: its error, empty when it cooked. A cooked request's scratch is removed.
std::string CookBatchRequest(const WebWgslCookRequest& request)
{
    std::string error;
    if (!CookWebWgslIntoPackage(request, error))
        return error.empty() ? std::string("WGSL cook failed") : error;
    std::error_code ec;
    fs::remove_all(request.ScratchDir, ec);
    return {};
}
} // namespace

std::vector<std::string> CookWebWgslBatch(const std::vector<WebWgslCookRequest>& requests, size_t jobs)
{
    std::vector<std::string> errors(requests.size());
    RunOnCookWorkers(requests.size(), jobs,
                     [&](size_t index) { errors[index] = CookBatchRequest(requests[index]); });
    return errors;
}

} // namespace GameEngine::Tools
