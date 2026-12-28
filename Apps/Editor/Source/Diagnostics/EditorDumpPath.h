#pragma once

#if defined(_WIN32)
#include <filesystem>
#include <string_view>

namespace GameEngine::Editor
{

/// Sets the folder of the Editor's dumps (EditorGlobalPaths::crashDumpsRoot). Main sets it once, before it
/// installs the crash handlers, so that a handler does not look up the folder. The copy is never released: a
/// fault during static destruction still finds it.
void SetEditorDumpFolder(const std::filesystem::path& folder);

/// The path of a new dump in the dump folder: Editor-<local date>-<local time>-<process id>-<reason>.dmp.
/// Empty before SetEditorDumpFolder.
std::filesystem::path EditorDumpPath(std::string_view reason);

} // namespace GameEngine::Editor
#endif
