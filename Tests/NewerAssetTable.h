#pragma once

#include "AssetDatabase/AssetStore_TextJsonl.h"

#include <gtest/gtest.h>

#include <string>

namespace GameEngine::TestUtils
{

inline std::string AssetTableFormatLine(int version)
{
    return R"({"format":"assetdb","version":)" + std::to_string(version) + "}";
}

// `table`, the text of a saved asset table, with the format line of the next version of the engine.
inline std::string AsNewerAssetTable(std::string table)
{
    constexpr int kVersion = AssetDatabase::AssetStore_TextJsonl::kFormatVersion;
    const std::string line = AssetTableFormatLine(kVersion);
    const size_t at = table.find(line);
    EXPECT_NE(at, std::string::npos) << "the table has no format line";
    return at == std::string::npos ? table : table.replace(at, line.size(), AssetTableFormatLine(kVersion + 1));
}

} // namespace GameEngine::TestUtils
