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

// shadercook.py infers each stage from its extension. Both stages of a program
// share their defines and include roots and can use one interpreter invocation.
bool CookStages(const WebWgslCookRequest& request, const fs::path& interpreter,
                std::vector<uint8_t>& vertexWgsl, std::vector<uint8_t>& fragmentWgsl, std::string& outError)
{
    fs::path vertex = request.ScratchDir / (request.DebugName + "_vs.vert");
    fs::path fragment = request.ScratchDir / (request.DebugName + "_fs.frag");
    if (!WriteTextFile(vertex, request.VertexSource, outError) ||
        !WriteTextFile(fragment, request.FragmentSource, outError))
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
    arguments.push_back(PathToUtf8(vertex));
    arguments.push_back(PathToUtf8(fragment));

    // RunProcessCaptured spawns the interpreter directly and merges its stderr
    // into the captured output: no shell parses this line, and the chain's
    // rejections (glslc, naga, tint) all arrive on stderr, where a cook failure
    // is only actionable with that text attached.
    const ShellProcessResult run = RunProcessCaptured(PathToUtf8(interpreter), arguments);
    if (run.exitCode != 0)
    {
        // The chain's output first: an export's warning shows the start of this text. Then both composed
        // sources, because the output carries line numbers into files that only exist in the scratch dir, and
        // the interpreter: no output can mean that it did not start, and then the message gives the fix.
        const std::string details =
            run.output.empty() ? std::string("No output. If the interpreter did not start, ") + kPythonFix + "."
                               : run.output;
        outError = "WGSL cook failed (exit " + std::to_string(run.exitCode) + "):\n" + details + "; vertex '" +
                   PathToUtf8(vertex) + "', fragment '" + PathToUtf8(fragment) + "', interpreter '" +
                   PathToUtf8(interpreter) + "'";
        return false;
    }
    return ReadBytes(vertex.replace_extension(".wgsl"), vertexWgsl, outError) &&
           ReadBytes(fragment.replace_extension(".wgsl"), fragmentWgsl, outError);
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
    if (!CookStages(request, python.Executable, vertexWgsl, fragmentWgsl, outError))
        return false;

    // SPIR-V: the package is rewritten with its own SPIR-V chunks intact and
    // the freshly cooked WGSL added beside them.
    Rendering::ShaderPackage pkg{};
    if (!Rendering::LoadShaderPkgFile(request.PackagePath, Rendering::ShaderSourceKind::SpirV, pkg, &outError))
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
