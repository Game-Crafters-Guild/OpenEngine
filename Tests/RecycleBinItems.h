#pragma once

#if defined(_WIN32)

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace GameEngine::TestUtils
{

/// One item of the Recycle Bin of Windows: a file $I with the path that the item had, and the item itself, $R.
struct RecycleBinItem
{
    std::filesystem::path Original;
    std::filesystem::path Info;
    std::filesystem::path Content;
};

/// The path in a $I file of Windows 10 or later: version, size and time (8 bytes each), the count of characters with
/// the zero at the end (4 bytes), then the characters. Empty for each other file. TestTempRoot reads at the exit, when
/// the locale facets of the C++ library can be gone, so this function opens no stream.
inline std::filesystem::path ReadOriginalPath(const std::filesystem::path& info)
{
    constexpr std::size_t kTextStart = 28;
    std::string bytes;
    if (const std::unique_ptr<std::FILE, int (*)(std::FILE*)> file(::_wfopen(info.c_str(), L"rb"), &std::fclose); file)
    {
        // A $I file holds one path, which has at most 32767 characters.
        bytes.resize(kTextStart + 32768 * sizeof(wchar_t));
        bytes.resize(std::fread(bytes.data(), 1, bytes.size(), file.get()));
    }
    if (bytes.size() < kTextStart + 2 || bytes[0] != 2)
        return {};
    std::wstring text;
    for (std::size_t at = kTextStart; at + 1 < bytes.size(); at += 2)
        text.push_back(static_cast<wchar_t>(static_cast<std::uint8_t>(bytes[at]) |
                                            static_cast<std::uint8_t>(bytes[at + 1]) << 8));
    return std::filesystem::path(text.substr(0, text.find(L'\0')));
}

/// The items that went to the Recycle Bin since `since` and that were `path`, a full path, or a part of it.
inline std::vector<RecycleBinItem> FindInRecycleBin(const std::filesystem::path& path,
                                                    std::filesystem::file_time_type since)
{
    namespace fs = std::filesystem;
    std::vector<RecycleBinItem> items;
    std::error_code ec;
    if (!path.has_relative_path())
        return items;
    // One folder for each user. Only the own one opens.
    for (const fs::directory_entry& user : fs::directory_iterator(path.root_path() / L"$Recycle.Bin", ec))
        for (const fs::directory_entry& entry : fs::directory_iterator(user.path(), ec))
        {
            const std::wstring name = entry.path().filename().wstring();
            std::error_code timeError;
            if (!name.starts_with(L"$I") || entry.last_write_time(timeError) < since || timeError)
                continue;
            fs::path original = ReadOriginalPath(entry.path());
            const auto [end, unused] = std::mismatch(path.begin(), path.end(), original.begin(), original.end());
            if (end == path.end())
                items.push_back({std::move(original), entry.path(), user.path() / (L"$R" + name.substr(2))});
        }
    return items;
}

/// Takes the same items out of the Recycle Bin, for good.
inline void RemoveFromRecycleBin(const std::filesystem::path& path, std::filesystem::file_time_type since)
{
    for (const RecycleBinItem& item : FindInRecycleBin(path, since))
    {
        std::error_code ec;
        std::filesystem::remove_all(item.Content, ec);
        std::filesystem::remove(item.Info, ec);
    }
}

} // namespace GameEngine::TestUtils

#endif
