#pragma once

// IdeWorkspaceFiles: the presets beside a generated module project. They name the editor's own build
// tree, so Build in an IDE is the editor's build, under the module's build lock (NativeBuildLock).

#include "NativeScripting/NativeBuildConfig.h"
#include "Platform/Process.h" // EnvironmentEdit

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
namespace NativeScripting
{

class IdeWorkspaceFiles
{
public:
    /// The CMakeUserPresets.json text: one configure and one build preset with the editor's Ninja tree,
    /// build type, SDK, build lock tool and active folder, and on Windows the compiler variables of
    /// `config.MsvcEnvBatch` that differ from this process's. `config` names NinjaExe and BuildLockTool.
    static std::string BuildPresetsContent(const NativeBuildConfig& config);

    /// Writes <EffectiveProjectDir>/CMakeUserPresets.json through a new file when the file is absent, or carries the
    /// editor's marker and the bytes of the record under .Cache/NativeScripts (an edited file stays, with a Log line).
    /// False, with `outError`: no marker, a failed existence check, an unreadable file, or a failed write.
    static bool WritePresets(const NativeBuildConfig& config, std::string& outError);
};

// The variables of an env batch (UTF-8 lines `set "NAME=value"`) whose value differs from this process's value read
// as UTF-8, each an edit that sets a value: what the compiler setup added or changed. Empty when the path is empty, the
// file cannot be read, or it is not UTF-8 (logged). The presets above and CMakeInvoker pass these to the child.
std::vector<Platform::EnvironmentEdit> ReadEnvBatchEdits(const std::filesystem::path& envBatch);

// The word of the line that the compiler-environment probe prints just before `set`. Bytes in front of that line (text
// of a shell's start-up commands) are not part of the environment.
inline constexpr std::string_view kProbeStartWord = "GE_COMPILER_ENVIRONMENT_FOLLOWS";

// The env batch ("@echo off", then UTF-8 `set "NAME=value"` lines) from what `set` printed under `cmd /U` (UTF-16LE)
// after the line of kProbeStartWord. Nullopt with `outError` when there is no such line, when the bytes after it are not
// UTF-16LE text, or when INCLUDE has no UCRT folder or LIB is empty: a partial vcvars run (cl: "cannot open crtdbg.h").
std::optional<std::string> CompilerEnvironmentBatch(std::string_view probeOutput, std::string& outError);

} // namespace NativeScripting
} // namespace GameEngine
