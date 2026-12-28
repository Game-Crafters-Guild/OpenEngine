#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>
#include <string>

namespace GameEngine
{

// Visits each C# source that a compile of `root` reads and each .csproj under it. It leaves out the generated trees
// (obj, bin, ScriptAssemblies), the sources that MSBuild generates and the folders that this user cannot read.
void VisitScriptFiles(const std::filesystem::path& root,
                      const std::function<void(const std::filesystem::directory_entry&)>& visit);

// The files that a build of the project's scripts reads, without their content. An open compares them with the inputs
// of the last build to know if the built assembly still holds the scripts that are on disk.
struct ScriptBuildInputs
{
    // Over the path, the size and the write time of each file, and the defines. A copy that gives a file a new write
    // time changes it.
    std::uint64_t Hash = 0;
    // C# sources only.
    std::size_t SourceCount = 0;
};

// Reads the C# sources and scripts projects under `scriptsRoot` and `otherFiles` (the project's csproj, the script API).
// `defines`: what the packages of the project define for its scripts.
// One walk over `scriptsRoot`: it can take most of a second on a cold disk, so call it on a worker.
ScriptBuildInputs ReadScriptBuildInputs(const std::filesystem::path& scriptsRoot,
                                        std::span<const std::filesystem::path> otherFiles,
                                        std::span<const std::string> defines);

// The record of the inputs beside `assembly`: GameEngine.Scripts.inputs. No record means that they changed.
bool IsBuiltFrom(const std::filesystem::path& assembly, const ScriptBuildInputs& inputs);
void RecordBuildInputs(const std::filesystem::path& assembly, const ScriptBuildInputs& inputs);

} // namespace GameEngine
