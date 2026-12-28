#pragma once

#if defined(_WIN32)

#include <filesystem>
#include <system_error>

namespace GameEngine::EditorTesting
{

/// `path` through the share that Windows makes of each drive for administrators. For the system that is another drive.
/// Empty when the user cannot open it.
inline std::filesystem::path NetworkPathOf(const std::filesystem::path& path)
{
    const std::filesystem::path share =
        std::filesystem::path(L"\\\\localhost") / (path.root_name().wstring().substr(0, 1) + L"$");
    std::error_code ec;
    return std::filesystem::exists(share / path.relative_path(), ec) ? share / path.relative_path()
                                                                      : std::filesystem::path();
}

} // namespace GameEngine::EditorTesting

#endif
