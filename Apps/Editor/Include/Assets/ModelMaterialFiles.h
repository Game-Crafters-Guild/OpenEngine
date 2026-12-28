#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "AssetCore/GUID.h"
#include "Events/Event.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

namespace GameEngine
{
class AssetManager;
class AssetRegistry;
struct EmbeddedImage;
struct ImportedMaterialData;
} // namespace GameEngine

namespace GameEngine::Editor
{

/// Keys of the project's asset database (AssetDatabase.assetdb) on a .material file that a model's export made: the id
/// of the model (MakerIdOfModel), and the material slot the file holds. A slot is its material's name as the model
/// spells it, or the slot's index when the material has no name; a file carries one of those two keys. Only the export
/// that creates the file writes them. Builds do not ship them: they are not in kRuntimeAssetMetadataKeys.
inline constexpr const char* kModelMaterialMakerMetaKey = "assets.material.madeFromModel";
inline constexpr const char* kModelMaterialNameMetaKey = "assets.material.madeFromModelMaterial";
inline constexpr const char* kModelMaterialIndexMetaKey = "assets.material.madeFromModelMaterialIndex";

/// Keys of the project's asset database on a picture file that a model's export wrote from an image the model embeds:
/// the id of the model (MakerIdOfModel), the index of the image in the model, and the FNV-1a 64 of the image's bytes as
/// last written (EmbeddedImage::ContentHash, in hexadecimal). The export that writes the file, or that takes an
/// unrecorded file of the same bytes, writes them. Builds do not ship them: they are not in kRuntimeAssetMetadataKeys.
inline constexpr const char* kModelPictureMakerMetaKey = "assets.texture.madeFromModel";
inline constexpr const char* kModelPictureImageMetaKey = "assets.texture.madeFromModelImage";
inline constexpr const char* kModelPictureHashMetaKey = "assets.texture.madeFromModelImageHash";

/// The .material file that holds the material slot `materialIndex` of a model, whose material is `material`: the file
/// that the project records this model made for the slot, in any folder and under any file name; else
/// Materials/<name>.material beside the model in any letter case, unless the project records it for another model or
/// slot; then Materials/<name> (<model file name>).material. <name> is ModelMaterialBridge::SlotName, the name of the
/// slot's document, or the name of an unnamed slot when that is not UTF-8. A new file name has '_' for each character
/// that file systems refuse. A deleted file whose record the project keeps holds its path for its model and slot.
/// Writes nothing.
std::filesystem::path ModelMaterialFilePath(const std::filesystem::path& modelFilePath,
                                            const GUID& modelGuid,
                                            uint32_t materialIndex,
                                            const ImportedMaterialData& material,
                                            AssetManager& assets);

// The file name of the model that the id `modelGuid` of a record names, for the log: the model at the path of the id
// first (MakerIdOfModel). "another model" when the registry no longer has it.
std::string ModelFileName(const GUID& modelGuid, const AssetRegistry& registry);

/// The id that a record of a file made by the model `modelGuid` names the model by: the id its path derives
/// (AssetRegistry::GetDerivedAssetGUID), which the model has in every session, also after a rename of this session.
/// The model's own id when its path derives none: a package, or a source that stores its ids.
GUID MakerIdOfModel(const GUID& modelGuid, const AssetRegistry& registry);

// Whether the project records a material slot whose material the model spells `materialName` by the slot's index: a
// material with no name.
bool SlotRecordedByIndex(std::string_view materialName);

// The files of one folder by their lowercase names, listed at most once: on a case-sensitive file system, a name that
// is not there in its own spelling is looked up in any letter case.
struct FolderListing
{
    std::filesystem::path folder;
    std::vector<std::pair<std::string, std::filesystem::path>> files;
};

// The ids by which a record can name a model: the id the caller has, the id of the model's path (MakerIdOfModel) and
// the id of its live record. `modelsAtPaths` (the record id of each model by the id of its path) is read on the first
// record whose id leads to the model but is not the id of its path, and kept for the other records.
struct ModelMakerIds
{
    GUID given;
    GUID pathGuid;
    GUID record;
    mutable std::optional<FastHashMap<GUID, GUID>> modelsAtPaths;
};

// The .material files that the project records one model made, with the key of the slot each holds, and the picture
// files it made, with the index of the image each holds. Listed the first time a slot or an image of the model asks, so
// that a placement reads the registry once for all slots and images of its model. `pictureFolder` lists the folder of
// the model's pictures once for all its images. `model` holds the ids of the model for all its slots and images.
struct FilesMadeByModel
{
    bool listed = false;
    bool picturesListed = false;
    std::vector<std::pair<std::string, std::filesystem::path>> files;
    std::vector<std::pair<uint32_t, std::filesystem::path>> pictures;
    FolderListing pictureFolder;
    std::optional<ModelMakerIds> model;
};

// The .material file of one material slot of a model. For a new file with the longer name made because another model
// made the file of the plain name: that file and its model. `unrecorded` is true for an existing file whose maker the
// project does not record.
struct ModelMaterialFile
{
    std::filesystem::path path;
    std::filesystem::path takenPath;
    GUID takenBy;
    bool unrecorded = false;
};

// The file of the material slot `materialIndex` of the model `modelGuid` at `modelFilePath` (ModelMaterialFilePath).
// `made` lists the files that the model made, once for all the slots of one placement.
ModelMaterialFile ChooseModelMaterialFile(const std::filesystem::path& modelFilePath,
                                          const GUID& modelGuid,
                                          uint32_t materialIndex,
                                          const ImportedMaterialData& material,
                                          AssetManager& assets,
                                          FilesMadeByModel& made);

/// Writes each image that the model `modelGuid` at `modelFilePath` embeds to a picture file of its own and returns the
/// file of each image by its index; an image with no bytes (an image file the asset database knows) has none. The file
/// of an image is the one that the project records this model made for it, in any folder and under any file name;
/// else <stem>_tex<index><ext> in the model folder's "textures" or "Textures" folder, in any letter case, when it is
/// not there, or when the project records no maker for it and it holds the image's bytes; else
/// <stem>_tex<index> (<model file name>)<ext>, with " <number>" after the model file name from number 2. A file this
/// model made is written again when the model's image changed and the file still holds the bytes the model wrote; a
/// file that changed after that, or of another model or of a person, is never written, and one Warning line names a
/// changed file of this model. One Info line names each file made beside another's.
FlatMap<uint32_t, std::filesystem::path> WriteModelPictures(const std::filesystem::path& modelFilePath,
                                                            const GUID& modelGuid,
                                                            std::span<const EmbeddedImage> images,
                                                            AssetManager& assets,
                                                            FilesMadeByModel& made);

/// When AssetManager::RenameAssetPath moves a model, a record of its made file that names its old path's GUID, or a
/// GUID that leads to it with no other model at that GUID's path, gets the GUID of its new path. A record that cannot
/// be written keeps the rename and gets one Warning line.
[[nodiscard]] EventSubscription KeepRecordsOfMadeFiles(AssetManager& assets);

} // namespace GameEngine::Editor
