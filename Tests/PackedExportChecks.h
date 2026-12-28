#pragma once

#include "Engine/Build/MaterialVariantCookTool.h"
#include "FileSystem/Content/ContentArchive.h"
#include "Rendering/ShaderCache/ShaderCacheArchive.h"
#include "Rendering/ShaderCache/ShaderProgramIndex.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::TestUtils
{
// The bytes of `path` ('/' separators) in the Content.gepak of the export at `contentRoot`. None when that packed file
// does not open or does not hold `path`.
inline std::optional<std::vector<std::uint8_t>> PackedFileBytes(const std::filesystem::path& contentRoot,
                                                                std::string_view path)
{
    std::string error;
    const std::optional<FileSystem::ContentArchive> archive =
        FileSystem::ContentArchive::Open(contentRoot / FileSystem::kContentArchiveFileName, error);
    std::vector<std::uint8_t> bytes;
    if (!archive || !archive->ReadFile(path, bytes, error))
        return std::nullopt;
    return bytes;
}

// Passes when the Content.gepak of the export at `contentRoot` holds `path` with `bytes` and no loose file is at `path`.
inline testing::AssertionResult ShipsPackedOnly(const std::filesystem::path& contentRoot, std::string_view path,
                                                std::string_view bytes)
{
    const std::optional<std::vector<std::uint8_t>> packed = PackedFileBytes(contentRoot, path);
    if (!packed)
        return testing::AssertionFailure() << path << " is not in the packed file";
    if (std::string_view(reinterpret_cast<const char*>(packed->data()), packed->size()) != bytes)
        return testing::AssertionFailure() << path << " is packed with other bytes (" << packed->size() << " bytes, "
                                           << bytes.size() << " expected)";
    if (std::filesystem::exists(contentRoot / path))
        return testing::AssertionFailure() << path << " is also loose beside the packed file";
    return testing::AssertionSuccess();
}

// Passes when the export at `contentRoot` has its Content.gepak, the packed file does not hold `path`, and no loose
// file is at `path`.
inline testing::AssertionResult ShipsNowhere(const std::filesystem::path& contentRoot, std::string_view path)
{
    if (std::filesystem::exists(contentRoot / path))
        return testing::AssertionFailure() << path << " ships as a loose file";
    std::string error;
    const std::optional<FileSystem::ContentArchive> archive =
        FileSystem::ContentArchive::Open(contentRoot / FileSystem::kContentArchiveFileName, error);
    if (!archive)
        return testing::AssertionFailure() << "the export's packed file does not open: " << error;
    if (archive->Contains(path))
        return testing::AssertionFailure() << path << " ships in the packed file";
    return testing::AssertionSuccess();
}

// Passes when the Content.gepak of the export at `contentRoot` holds the program index and exactly the cooked programs
// that the record of the material cook in `cookCache` names, and the record names at least one.
inline testing::AssertionResult PacksTheCookedPrograms(const std::filesystem::path& contentRoot,
                                                       const std::filesystem::path& cookCache)
{
    const std::optional<MaterialCookRecord> record = ReadMaterialCookRecord(cookCache);
    if (!record || record->Packages.empty())
        return testing::AssertionFailure() << "the record of the material cook names no program";
    std::string error;
    const std::optional<FileSystem::ContentArchive> archive =
        FileSystem::ContentArchive::Open(contentRoot / FileSystem::kContentArchiveFileName, error);
    if (!archive)
        return testing::AssertionFailure() << "the export's packed file does not open: " << error;

    const std::string folder = std::string(Rendering::kShaderCacheEntryPrefix) + '/';
    if (!archive->Contains(folder + Rendering::kShaderProgramIndexFileName))
        return testing::AssertionFailure() << "the packed file does not hold the program index";
    std::set<std::string> cooked;
    for (const std::filesystem::path& package : record->Packages)
        cooked.insert(folder + PathToUtf8(package.lexically_relative(cookCache)));
    std::set<std::string> packed;
    for (const std::string& path : archive->PathsUnder(Rendering::kShaderCacheEntryPrefix))
        if (path.ends_with(".shaderpkg"))
            packed.insert(path);
    std::vector<std::string> different;
    std::ranges::set_symmetric_difference(cooked, packed, std::back_inserter(different));
    if (!different.empty())
        return testing::AssertionFailure() << "the cook names " << cooked.size()
                                           << " programs and the packed file holds " << packed.size()
                                           << "; the first one that only one of them has is " << different.front();
    return testing::AssertionSuccess();
}
} // namespace GameEngine::TestUtils
