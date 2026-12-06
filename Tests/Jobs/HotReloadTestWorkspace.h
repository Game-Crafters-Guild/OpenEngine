#pragma once

#include <filesystem>
#include <system_error>

namespace GameEngine
{

// The compiler takes the parent of the assembly's directory as the project root
// and enumerates every .cs file beneath it, so the assembly sits one directory
// below the test's workspace; directly inside it, the root would be the system
// temp directory and the enumeration would walk all of it.
inline std::filesystem::path WorkspaceAssemblyPath(const std::filesystem::path& workspace)
{
    std::error_code error;
    std::filesystem::create_directories(workspace / "Assemblies", error);
    return workspace / "Assemblies" / "GameEngine.Scripts.dll";
}

} // namespace GameEngine
