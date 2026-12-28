#include "ScriptBuildInputs.h"

#include "FileSystem/SharedFileRead.h"
#include "Logger/Logger.h"
#include "Scripting/PathResolver.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"

#include <format>
#include <fstream>
#include <string>
#include <system_error>

namespace GameEngine
{
namespace
{
std::filesystem::path RecordPath(std::filesystem::path assembly)
{
    return assembly.replace_extension(".inputs");
}

std::string RecordText(const ScriptBuildInputs& inputs)
{
    return std::format("{:016x}", inputs.Hash);
}

std::uint64_t HashFile(const std::string& name, const std::filesystem::directory_entry& file)
{
    std::error_code ec;
    const std::uintmax_t size = file.file_size(ec);
    const auto written = file.last_write_time(ec).time_since_epoch().count();
    return Hashing::Fnv1a64Value(Hashing::Fnv1a64Value(Hashing::Fnv1a64(name), size), written);
}

bool IsGeneratedScriptSource(const std::filesystem::path& file)
{
    const std::string fileName = PathToUtf8(file.filename());
    const std::string path = PathToUtf8(file);
    return fileName == "AssemblyInfo.cs" || (fileName.size() > 5 && fileName.ends_with(".g.cs")) ||
           path.find(".NETCoreApp,Version=") != std::string::npos || path.find("/obj/") != std::string::npos;
}
} // namespace

void VisitScriptFiles(const std::filesystem::path& root,
                      const std::function<void(const std::filesystem::directory_entry&)>& visit)
{
    if (root.empty())
        return;
    std::error_code ec;
    std::filesystem::recursive_directory_iterator it(root, std::filesystem::directory_options::skip_permission_denied, ec);
    if (ec)
        return;
    for (; it != std::filesystem::recursive_directory_iterator(); ++it)
    {
        try
        {
            if (it->is_directory())
            {
                const std::string name = PathToUtf8(it->path().filename());
                if (name == "obj" || name == "bin" || name == ScriptingPaths::kScriptAssembliesFolderName)
                    it.disable_recursion_pending();
                continue;
            }
            const std::filesystem::path extension = it->path().extension();
            if ((extension == ".cs" && it->is_regular_file() && !IsGeneratedScriptSource(it->path())) ||
                (extension == ".csproj" && it->is_regular_file()))
                visit(*it);
        }
        catch (...)
        { /* ignore bad entries */
        }
    }
}

ScriptBuildInputs ReadScriptBuildInputs(const std::filesystem::path& scriptsRoot,
                                        std::span<const std::filesystem::path> otherFiles,
                                        std::span<const std::string> defines)
{
    ScriptBuildInputs inputs;
    // A sum, because no order of the walk is given.
    VisitScriptFiles(scriptsRoot, [&](const std::filesystem::directory_entry& file) {
        inputs.Hash += HashFile(PathToUtf8(file.path().lexically_relative(scriptsRoot)), file);
        inputs.SourceCount += file.path().extension() == ".cs" ? 1 : 0;
    });
    for (const std::filesystem::path& path : otherFiles)
    {
        std::error_code ec;
        const std::filesystem::directory_entry file(path, ec);
        if (!ec && file.exists(ec))
            inputs.Hash += HashFile(PathToUtf8(path.filename()), file);
    }
    for (const std::string& define : defines)
        inputs.Hash += Hashing::Fnv1a64(define);
    return inputs;
}

bool IsBuiltFrom(const std::filesystem::path& assembly, const ScriptBuildInputs& inputs)
{
    String record;
    return ReadFileTextShared(RecordPath(assembly), record) && record == RecordText(inputs);
}

void RecordBuildInputs(const std::filesystem::path& assembly, const ScriptBuildInputs& inputs)
{
    std::ofstream out(RecordPath(assembly), std::ios::binary | std::ios::trunc);
    out << RecordText(inputs);
    out.close();
    if (!out)
        Logger::Log::Warning("Cannot write '{}', so the next open of the project compiles its scripts again",
                             PathToNativeUtf8(RecordPath(assembly)));
}

} // namespace GameEngine
