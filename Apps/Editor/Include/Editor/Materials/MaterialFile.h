#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
class MaterialAsset;
struct MaterialDocument;
} // namespace GameEngine

namespace GameEngine::Editor::MaterialRows
{

/// The fix that the line for a failed write of a material file states.
inline constexpr std::string_view kMaterialWriteFix =
    "Check that the file and its folder are not read-only, that the disk has free space and that no other program "
    "holds the file, then try again.";

/// The undo snapshot of a material edit: the file's bytes as they are on disk, without the keys the
/// load fills in and with a MaterialX source in its own format. False, with `outBytes` empty, when
/// the file cannot be read.
bool ReadMaterialFileSnapshot(const std::filesystem::path& path, std::vector<std::uint8_t>& outBytes);

/// The keys of the material file's "properties", in the file's order. Empty when the file cannot
/// be read or is not a JSON material (a MaterialX source).
std::vector<std::string> ReadMaterialFilePropertyKeys(const std::filesystem::path& path);

/// True when another asset has the path of `asset` now: the file of `asset` was deleted, and the file of the other one
/// got its name. The registry answers, because the text cannot: a pull changes the text of a file that keeps its asset.
bool HasFileOfAnotherAsset(const MaterialAsset& asset);

/// Writes into the asset's file only the members that differ between its loaded document and `edited`;
/// the other text and a change on disk not loaded yet stay. An edit also writes the GUID of each texture that
/// the file names by its path only. A file that is not a JSON object is written whole, and only when it loads as a
/// material. Returns false, with one error line that names the file, when the read or write is refused or fails, or
/// when HasFileOfAnotherAsset.
bool WriteMaterialEdit(const MaterialAsset& asset, const MaterialDocument& edited);

/// Loads the asset's file again after the editor wrote it, also when the asset manager does not hold this instance.
/// The textures that the file names by path are found; MaterialAsset::Reload alone finds none outside an asset load.
/// Does nothing when HasFileOfAnotherAsset.
void ReloadMaterial(MaterialAsset& asset);

} // namespace GameEngine::Editor::MaterialRows
