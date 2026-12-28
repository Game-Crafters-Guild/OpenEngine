#pragma once

#include "AssetCore/AssetTypes.h"
#include "Types/Types.h"

#include <span>
#include <string_view>

namespace GameEngine
{

/// Where an export puts the staged files of an asset type.
enum class StagedAssetPlace : uint8
{
    /// Inside Content.gepak: the type's reader takes the file through the mounted content.
    Packed,
    /// Inside Content.gepak with every part stored as is: a reader that reads the file by range decodes nothing.
    PackedAsIs,
    /// Loose beside Content.gepak: the type's reader opens the disk until the step that the row names.
    Loose,
};

/// One row of the export's place table: an asset type, its place, and the reader line that makes the place (for a
/// Loose row, also the step that packs it).
struct StagedAssetPlacement
{
    AssetType Type = AssetType::Unknown;
    StagedAssetPlace Place = StagedAssetPlace::Loose;
    std::string_view Reason;
};

/// The export's place table, one row per asset type. A type with no row stays loose, and the export tests fail for
/// it. A file of no asset type stays loose when it is a shared library (`.dll`, `.so`, `.so.N`, `.dylib`), which the
/// system's loader opens by path, or a license or notice, which people read beside the game. Every file under a folder
/// whose name ends in `.framework`, `.bundle`, `.dSYM`, `.app` or `.plugin` stays loose with it.
std::span<const StagedAssetPlacement> StagedAssetPlacements();

} // namespace GameEngine
