#include "Diagnostics/EditorDumpPath.h"

#if defined(_WIN32)
#include "Platform/Process.h"

#include <format>
#include <string>

#include <windows.h>

namespace GameEngine::Editor
{
namespace
{
const std::filesystem::path* s_DumpFolder = nullptr;
}

void SetEditorDumpFolder(const std::filesystem::path& folder)
{
    s_DumpFolder = new std::filesystem::path(folder);
}

std::filesystem::path EditorDumpPath(std::string_view reason)
{
    if (!s_DumpFolder)
        return {};
    // GetLocalTime, not the time-zone database: a crash handler calls this, and the database loads on first use.
    SYSTEMTIME now{};
    GetLocalTime(&now);
    const std::string name = std::format("Editor-{:04}{:02}{:02}-{:02}{:02}{:02}-{}-{}.dmp", now.wYear, now.wMonth,
                                         now.wDay, now.wHour, now.wMinute, now.wSecond,
                                         Platform::GetCurrentProcessId(), reason);
    return *s_DumpFolder / name;
}

} // namespace GameEngine::Editor
#endif
