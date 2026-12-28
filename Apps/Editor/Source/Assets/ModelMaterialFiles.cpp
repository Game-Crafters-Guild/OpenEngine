#include "Assets/ModelMaterialFiles.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetPathKey.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ModelAsset.h"
#include "Assets/Textures/TextureMimeType.h"
#include "Core/ApplicationPaths.h"
#include "Engine/Rendering/ModelMaterialBridge.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "Logger/Logger.h"
#include "Types/ByteBuffer.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <optional>
#include <system_error>

namespace GameEngine::Editor
{

// `path` if it exists, else the file of its folder whose name differs only in ASCII letter case, else an empty path.
// Names that differ only in letter case are one file on Windows and macOS, and one asset id on every platform. With
// `listing`, the folder is listed once into it and later lookups in that folder read the list (a walk of an OPFS folder
// can stall the frame loop). A file made after the listing is found by its exact name only.
static std::filesystem::path FindFileInAnyCase(const std::filesystem::path& path, FolderListing* listing = nullptr)
{
    std::error_code ec;
    if (FileSystem::IsNameTaken(path))
        return path;
    if (!FileSystem::IsCaseSensitive())
        return {};
    const std::string wanted = LowerCaseFileName(path);
    if (listing && listing->folder == path.parent_path())
    {
        for (const auto& [name, file] : listing->files)
        {
            if (name == wanted)
                return file;
        }
        return {};
    }
    if (listing)
    {
        listing->folder = path.parent_path();
        listing->files.clear();
    }
    std::filesystem::path found;
    for (std::filesystem::directory_iterator it(path.parent_path(), ec), end; !ec && it != end; it.increment(ec))
    {
        std::string name = LowerCaseFileName(it->path());
        if (found.empty() && name == wanted)
            found = it->path();
        if (!listing && !found.empty())
            break;
        if (listing)
            listing->files.emplace_back(std::move(name), it->path());
    }
    return found;
}

bool SlotRecordedByIndex(std::string_view materialName)
{
    return materialName.empty();
}

// The material slot `materialIndex`, whose material the model spells `materialName`, as records are compared: "=" and
// its name in lower case, since names that differ only in ASCII letter case name one file, or "#<index>". The "=" keeps
// a material named "#1" apart from the slot of index 1.
static std::string SlotKey(uint32_t materialIndex, std::string_view materialName)
{
    if (SlotRecordedByIndex(materialName))
        return "#" + std::to_string(materialIndex);
    return "=" + ToLowerAscii(materialName);
}

// The model that made the file `path`, as the project's asset database records it under `makerKey`
// (kModelMaterialMakerMetaKey for a .material file, kModelPictureMakerMetaKey for a picture), or a null id for a file
// with no record: a file made by hand, by an Editor before the record, or in a store that refused the record.
static GUID RecordedMaker(const std::filesystem::path& path, const char* makerKey, const AssetRegistry& registry)
{
    std::string value;
    if (!registry.TryGetMetaValue(path, makerKey, value))
        return GUID::Null();
    return GUID(String(value.c_str()));
}

// The model that made the .material file `path` (RecordedMaker).
static GUID MaterialFileMaker(const std::filesystem::path& path, const AssetRegistry& registry)
{
    return RecordedMaker(path, kModelMaterialMakerMetaKey, registry);
}

// The key (SlotKey) of the material slot that the project records the .material file `path` holds, or an empty key.
static std::string MaterialFileSlot(const std::filesystem::path& path, const AssetRegistry& registry)
{
    std::string value;
    if (registry.TryGetMetaValue(path, kModelMaterialNameMetaKey, value) && !value.empty())
        return SlotKey(0, value);
    uint32_t index = 0;
    if (!registry.TryGetMetaValue(path, kModelMaterialIndexMetaKey, value))
        return {};
    const char* end = value.data() + value.size();
    const auto [last, error] = std::from_chars(value.data(), end, index);
    return error == std::errc{} && last == end ? SlotKey(index, {}) : std::string{};
}

GUID MakerIdOfModel(const GUID& modelGuid, const AssetRegistry& registry)
{
    AssetMetadata metadata{};
    if (!registry.TryGetAssetMetadata(modelGuid, metadata))
        return modelGuid;
    const GUID pathGuid = registry.GetDerivedAssetGUID(metadata.Path);
    return pathGuid.IsNull() ? modelGuid : pathGuid;
}

// The record id of each registered model by the id that its path derives (GetDerivedAssetGUID). A model that a rename
// of this session moved holds another id than its path's, and a later rename can drop the redirect between the two,
// so only the paths tell which model stands at the path of an id. `snapshot` is GetAssetIndexSnapshot.
using ModelsByPathGuid = FastHashMap<GUID, GUID>;

static ModelsByPathGuid ModelsAtTheirPaths(std::span<const AssetIndexRecord> snapshot, const AssetRegistry& registry)
{
    ModelsByPathGuid models;
    for (const AssetIndexRecord& record : snapshot)
    {
        if (record.Type != AssetType::Model)
            continue;
        const GUID pathGuid = registry.GetDerivedAssetGUID(record.Path);
        if (!pathGuid.IsNull())
            models.insert_or_assign(pathGuid, record.Guid);
    }
    return models;
}

// The record id of the model that stands at the path whose derived id is `pathGuid`, or a null id.
static GUID ModelAtPathOf(const GUID& pathGuid, const ModelsByPathGuid& models)
{
    const auto found = models.find(pathGuid);
    return found == models.end() ? GUID::Null() : found->second;
}

// The ids of the model `modelGuid`, found on the first call for `made` and kept there for its other slots and images.
static const ModelMakerIds& MakerIdsOf(const GUID& modelGuid, const AssetRegistry& registry, FilesMadeByModel& made)
{
    if (!made.model)
        made.model =
            ModelMakerIds{modelGuid, MakerIdOfModel(modelGuid, registry), registry.ResolveRecordGuid(modelGuid)};
    return *made.model;
}

// Whether the project records under `makerKey` (RecordedMaker) that the model `model` made the file `path`. A record
// names the model that stands at the path of its id; at a path where no model stands, the model that the id or its
// redirects lead to.
static bool MadeBy(const std::filesystem::path& path, const char* makerKey, const ModelMakerIds& model,
                   const AssetRegistry& registry)
{
    const GUID maker = RecordedMaker(path, makerKey, registry);
    if (maker.IsNull())
        return false;
    if (maker == model.pathGuid)
        return true;
    if (maker != model.given && registry.ResolveRecordGuid(maker) != model.record)
        return false;
    // The id leads to this model, but another model can stand at the path of the id: it took the name that this model
    // left, and this model holds the id or an old redirect leads the id to it.
    if (!model.modelsAtPaths)
        model.modelsAtPaths = ModelsAtTheirPaths(registry.GetAssetIndexSnapshot(), registry);
    const GUID atPath = ModelAtPathOf(maker, *model.modelsAtPaths);
    return atPath.IsNull() || atPath == model.record;
}

// Whether the project records that the model `model` made the .material file `path` for the slot `slot` (SlotKey).
static bool IsRecordedFor(const std::filesystem::path& path, const ModelMakerIds& model, const std::string& slot,
                          const AssetRegistry& registry)
{
    return MadeBy(path, kModelMaterialMakerMetaKey, model, registry) &&
           MaterialFileSlot(path, registry) == slot;
}

// The index of the image that the project records the picture file `path` holds, or nothing.
static std::optional<uint32_t> PictureImage(const std::filesystem::path& path, const AssetRegistry& registry)
{
    std::string value;
    if (!registry.TryGetMetaValue(path, kModelPictureImageMetaKey, value))
        return std::nullopt;
    uint32_t index = 0;
    const char* end = value.data() + value.size();
    const auto [last, error] = std::from_chars(value.data(), end, index);
    if (error != std::errc{} || last != end)
        return std::nullopt;
    return index;
}

// Whether the project records that the model `model` made the picture file `path` for its image `image`.
static bool IsPictureRecordedFor(const std::filesystem::path& path, const ModelMakerIds& model, uint32_t image,
                                 const AssetRegistry& registry)
{
    return MadeBy(path, kModelPictureMakerMetaKey, model, registry) &&
           PictureImage(path, registry) == image;
}

// The file `path` in any letter case; else `path` itself when the project records under `makerKey` (RecordedMaker)
// the model that made it, though the file is gone; else an empty path. A deleted file's record lives until the asset
// store clears it, which it does only when nothing refers to the file. Until then another model does not take the path,
// and the model that made the file makes it again there, with its old id and the imported values, not the author's
// edits.
static std::filesystem::path FindRecordedFile(const std::filesystem::path& path, const char* makerKey,
                                              const AssetRegistry& registry, FolderListing* listing = nullptr)
{
    std::filesystem::path found = FindFileInAnyCase(path, listing);
    if (found.empty() && !RecordedMaker(path, makerKey, registry).IsNull())
        found = path;
    return found;
}

// The .material file `path` (FindRecordedFile).
static std::filesystem::path FindMaterialFile(const std::filesystem::path& path, const AssetRegistry& registry)
{
    return FindRecordedFile(path, kModelMaterialMakerMetaKey, registry);
}

// "<name> (<model file name>).material" in `folder`, with " <number>" after the model file name from number 2, with
// '_' for each refused character: the file of a slot whose plain file is another's.
static std::filesystem::path LongerMaterialFilePath(const std::filesystem::path& folder, const std::string& name,
                                                    const std::string& modelFileName, uint32_t number)
{
    const std::string suffix = number == 1 ? modelFileName : modelFileName + " " + std::to_string(number);
    return folder /
        PathFromUtf8(ApplicationPaths::ReplaceRefusedNameCharacters(name + " (" + suffix + ")") + ".material");
}

// The folder of the pictures that the model at `modelFilePath` embeds. A glTF ships its external images in its own
// lowercase "textures/" folder. On a case-insensitive file system that is the same folder as "Textures/", so the
// extracted copies join the originals. On a case-sensitive file system (OPFS on web) the two names are distinct
// folders, so the model's existing folder is used and both platforms end up with one. The choice of the folder takes
// single exists() probes only: iterating the folder proxy-walks OPFS from the main thread and can stall the frame loop.
static std::filesystem::path PictureFolder(const std::filesystem::path& modelFilePath)
{
    const std::filesystem::path modelDir = modelFilePath.parent_path();
    std::error_code ec;
    std::filesystem::path folder = modelDir / "textures";
    if (!std::filesystem::is_directory(folder, ec))
        folder = modelDir / "Textures";
    return folder;
}

// Adds the file `path` that the project records for `key` (a slot or an image) to `files`. Several files recorded for
// one key (a merge of two versions of the asset database): the one in `folder`, then the first by path, so the answer
// does not depend on the registry's order.
template <typename Key>
static void KeepRecordedFile(std::vector<std::pair<Key, std::filesystem::path>>& files, Key key,
                             const std::filesystem::path& path, const AssetPath& folder)
{
    const auto same =
        std::find_if(files.begin(), files.end(), [&](const auto& file) { return file.first == key; });
    if (same == files.end())
    {
        files.emplace_back(std::move(key), path);
        return;
    }
    const bool beside = AssetPath(path.parent_path()) == folder;
    const bool keptBeside = AssetPath(same->second.parent_path()) == folder;
    if (beside != keptBeside ? beside : path < same->second)
        same->second = path;
}

// Lists the .material files and the picture files that the project records the model `modelGuid` made, in any folder
// and under any file name, so that a renamed or moved model, and a file that the author renamed or moved, keep their
// slot or image. `materialFolder` and `pictureFolder` are the folders beside the model (KeepRecordedFile). An empty
// `pictureFolder` lists no picture files, so a material lookup reads no record of a texture.
static void ListFilesMadeByModel(const GUID& modelGuid, const std::filesystem::path& materialFolder,
                                 const std::filesystem::path& pictureFolder, const AssetRegistry& registry,
                                 FilesMadeByModel& made)
{
    const bool withPictures = !pictureFolder.empty();
    if (made.listed && (made.picturesListed || !withPictures))
        return;
    // A second listing adds the picture files only.
    const bool withMaterials = !made.listed;
    made.listed = true;
    made.picturesListed = withPictures;
    // One snapshot of the registry, not a metadata lookup for each file. The record of each file is still read by its
    // path, under the registry's read lock (RecordedMaker).
    const ModelMakerIds& model = MakerIdsOf(modelGuid, registry, made);
    for (const AssetIndexRecord& record : registry.GetAssetIndexSnapshot())
    {
        const bool material = record.Type == AssetType::Material;
        if (material ? !withMaterials : !withPictures || record.Type != AssetType::Texture)
            continue;
        if (!MadeBy(record.Path, material ? kModelMaterialMakerMetaKey : kModelPictureMakerMetaKey, model, registry))
            continue;
        // A file whose folder is gone cannot be made again there: its slot or image gets a file beside the model.
        std::error_code ec;
        if (!std::filesystem::is_directory(record.Path.OnDisk().parent_path(), ec))
            continue;
        if (!material)
        {
            if (const std::optional<uint32_t> image = PictureImage(record.Path, registry))
                KeepRecordedFile(made.pictures, *image, record.Path, pictureFolder);
            continue;
        }
        std::string slot = MaterialFileSlot(record.Path, registry);
        if (!slot.empty())
            KeepRecordedFile(made.files, std::move(slot), record.Path, materialFolder);
    }
}

ModelMaterialFile ChooseModelMaterialFile(const std::filesystem::path& modelFilePath,
                                                 const GUID& modelGuid,
                                                 uint32_t materialIndex,
                                                 const ImportedMaterialData& material,
                                                 AssetManager& assets,
                                                 FilesMadeByModel& made)
{
    // A name that is not UTF-8 gives no file name: its file takes the name of an unnamed slot.
    std::string name = Engine::Renderer::ModelMaterialBridge::SlotName(material, materialIndex);
    if (!PathFromUtf8IfValid(name))
        name = Engine::Renderer::ModelMaterialBridge::SlotName(ImportedMaterialData{}, materialIndex);
    const std::string slot = SlotKey(materialIndex, material.Name.c_str());
    // A new file gets '_' for each refused character. An existing file of the name as written stays in use.
    const std::string newName = ApplicationPaths::ReplaceRefusedNameCharacters(name);
    const std::filesystem::path folder = modelFilePath.parent_path() / "Materials";
    const AssetRegistry& registry = assets.GetRegistry();

    // The file of the plain name beside the model comes first, then the file of the longer name, when the project
    // records it for this model and slot. Then no list is read.
    std::filesystem::path plain = FindMaterialFile(folder / PathFromUtf8(name + ".material"), registry);
    if (plain.empty() && newName != name)
        plain = FindMaterialFile(folder / PathFromUtf8(newName + ".material"), registry);
    const GUID plainMaker = plain.empty() ? GUID::Null() : MaterialFileMaker(plain, registry);
    const ModelMakerIds& model = MakerIdsOf(modelGuid, registry, made);
    const bool plainMadeByModel = !plainMaker.IsNull() && MadeBy(plain, kModelMaterialMakerMetaKey, model, registry);
    if (plainMadeByModel && MaterialFileSlot(plain, registry) == slot)
        return {std::move(plain), {}, GUID::Null()};
    const std::string modelFileName = PathToUtf8(modelFilePath.filename());
    if (std::filesystem::path own = FindMaterialFile(LongerMaterialFilePath(folder, name, modelFileName, 1), registry);
        !own.empty() && IsRecordedFor(own, model, slot, registry))
        return {std::move(own), {}, GUID::Null()};

    ListFilesMadeByModel(modelGuid, folder, {}, registry, made);
    for (const auto& [madeSlot, madePath] : made.files)
    {
        if (madeSlot == slot)
            return {madePath, {}, GUID::Null()};
    }
    if (plain.empty())
        return {folder / PathFromUtf8(newName + ".material"), {}, GUID::Null()};
    // Scenes refer to the file by id, and no record says whose it is: every model with a slot of this name uses it.
    if (plainMaker.IsNull())
        return {std::move(plain), {}, GUID::Null(), true};

    // Another model made the file of the plain name, or this model made it for another slot whose name gives the same
    // file name: "<name> (<model file name>).material", with a number after the model file name when that file is
    // another's too. A file of this slot made earlier in the same export is not in the list, so it is read here.
    for (uint32_t number = 1;; ++number)
    {
        std::filesystem::path longer = LongerMaterialFilePath(folder, name, modelFileName, number);
        std::filesystem::path existing = FindMaterialFile(longer, registry);
        if (existing.empty() && plainMadeByModel)
            return {std::move(longer), {}, GUID::Null()};
        if (existing.empty())
            return {std::move(longer), std::move(plain), plainMaker};
        if (MaterialFileMaker(existing, registry).IsNull())
            return {std::move(existing), {}, GUID::Null(), true};
        if (IsRecordedFor(existing, model, slot, registry))
            return {std::move(existing), {}, GUID::Null()};
    }
}

std::filesystem::path ModelMaterialFilePath(const std::filesystem::path& modelFilePath,
                                            const GUID& modelGuid,
                                            uint32_t materialIndex,
                                            const ImportedMaterialData& material,
                                            AssetManager& assets)
{
    FilesMadeByModel made;
    return ChooseModelMaterialFile(modelFilePath, modelGuid, materialIndex, material, assets, made).path;
}

// "<stem>_tex<image><extension>" for `number` 0, else "<stem>_tex<image> (<model file name>)<extension>", with
// " <number>" after the model file name from number 2. The stem and the model file name keep their spelling as the file
// system gives it.
static std::filesystem::path PictureFileName(const std::filesystem::path& modelFilePath, uint32_t image,
                                             std::string_view extension, uint32_t number)
{
    std::filesystem::path name = modelFilePath.stem();
    name += "_tex" + std::to_string(image);
    if (number > 0)
    {
        name += " (";
        name += modelFilePath.filename();
        name += number == 1 ? std::string(")") : " " + std::to_string(number) + ")";
    }
    name += std::string(extension);
    return name;
}

// Whether the file `path` holds the bytes of `image`. The file is read only when its size is the image's size.
static bool HoldsImage(const std::filesystem::path& path, const EmbeddedImage& image)
{
    std::error_code ec;
    const std::uintmax_t size = std::filesystem::file_size(path, ec);
    if (ec || size != image.Data.Size())
        return false;
    ByteBuffer bytes;
    return ReadFileBytesShared(path, bytes) && bytes.Size() == image.Data.Size() &&
           std::memcmp(bytes.Data(), image.Data.Data(), bytes.Size()) == 0;
}

// The FNV-1a 64 hash `hash` of a picture's bytes as the hash record of its file holds it (kModelPictureHashMetaKey).
static std::string PictureHashText(uint64_t hash)
{
    char text[16];
    const auto [end, error] = std::to_chars(text, text + sizeof(text), hash, 16);
    return error == std::errc{} ? std::string(text, end) : std::string{};
}

// The hash text (PictureHashText) of the bytes of the file `path`, or an empty text when the file cannot be read.
static std::string FileHashText(const std::filesystem::path& path)
{
    ByteBuffer bytes;
    if (!ReadFileBytesShared(path, bytes))
        return {};
    return PictureHashText(Hashing::Fnv1a64(bytes.Data(), bytes.Size()));
}

// How the export treats the picture file of one image.
enum class PictureUse : uint8_t
{
    Own,  // This model made the file for this image: it is written again when the image changed and the file still
          // holds the bytes that the model wrote.
    New,  // No file is there: it is written.
    Take, // A file with no recorded maker holds the image's bytes: it is not written, and the model's record is added.
};

// The picture file of one image. For a new file beside another's: that file and its recorded maker (null for a file
// with no recorded maker). An empty path when no name is free.
struct ModelPictureFile
{
    std::filesystem::path path;
    PictureUse use = PictureUse::New;
    std::filesystem::path takenPath;
    GUID takenBy;
};

// The picture file of the image `image` of the model `modelGuid` at `modelFilePath` in `folder` (WriteModelPictures).
static ModelPictureFile ChooseModelPictureFile(const std::filesystem::path& modelFilePath,
                                               const std::filesystem::path& folder, const GUID& modelGuid,
                                               uint32_t image, const EmbeddedImage& bytes,
                                               const AssetRegistry& registry, FilesMadeByModel& made)
{
    const std::string_view extension = TextureExtensionFromMime(bytes.MimeType);
    const std::filesystem::path plainPath = folder / PictureFileName(modelFilePath, image, extension, 0);
    std::filesystem::path plain =
        FindRecordedFile(plainPath, kModelPictureMakerMetaKey, registry, &made.pictureFolder);
    const ModelMakerIds& model = MakerIdsOf(modelGuid, registry, made);
    if (!plain.empty() && IsPictureRecordedFor(plain, model, image, registry))
        return {std::move(plain), PictureUse::Own};
    if (std::filesystem::path own = FindRecordedFile(folder / PictureFileName(modelFilePath, image, extension, 1),
                                                     kModelPictureMakerMetaKey, registry, &made.pictureFolder);
        !own.empty() && IsPictureRecordedFor(own, model, image, registry))
        return {std::move(own), PictureUse::Own};

    ListFilesMadeByModel(modelGuid, modelFilePath.parent_path() / "Materials", folder, registry, made);
    // A file of another format (a model re-exported with a JPEG in place of a PNG) is not written with the new bytes.
    for (const auto& [madeImage, madePath] : made.pictures)
    {
        if (madeImage == image && LowerCaseExtension(madePath) == extension)
            return {madePath, PictureUse::Own};
    }
    if (plain.empty())
        return {plainPath, PictureUse::New};
    // A file with no recorded maker that holds the image is the model's picture, written by an Editor before the
    // record: it keeps its name and id.
    const GUID plainMaker = RecordedMaker(plain, kModelPictureMakerMetaKey, registry);
    if (plainMaker.IsNull() && HoldsImage(plain, bytes))
        return {std::move(plain), PictureUse::Take};

    // Another model made the file of the plain name, a person put another picture there, or this model made it for
    // another image: "<stem>_tex<image> (<model file name>)", with a number when that file is another's too.
    const bool plainMadeByModel =
        !plainMaker.IsNull() && MadeBy(plain, kModelPictureMakerMetaKey, model, registry);
    // A folder that the user may not search refuses each name, so the search has an end.
    constexpr uint32_t kLastNumber = 999;
    for (uint32_t number = 1; number <= kLastNumber; ++number)
    {
        std::filesystem::path longer = folder / PictureFileName(modelFilePath, image, extension, number);
        std::filesystem::path existing =
            FindRecordedFile(longer, kModelPictureMakerMetaKey, registry, &made.pictureFolder);
        if (existing.empty() && plainMadeByModel)
            return {std::move(longer), PictureUse::New};
        if (existing.empty())
            return {std::move(longer), PictureUse::New, std::move(plain), plainMaker};
        if (IsPictureRecordedFor(existing, model, image, registry))
            return {std::move(existing), PictureUse::Own};
        if (RecordedMaker(existing, kModelPictureMakerMetaKey, registry).IsNull() && HoldsImage(existing, bytes))
            return {std::move(existing), PictureUse::Take};
    }
    return {};
}

std::string ModelFileName(const GUID& modelGuid, const AssetRegistry& registry)
{
    AssetMetadata model{};
    const bool held = registry.TryGetAssetMetadata(modelGuid, model);
    if (!held || registry.GetDerivedAssetGUID(model.Path) != modelGuid)
    {
        // Another model can stand at the path of the id after a rename of this session: one pass over the registry
        // for this log line.
        const GUID atPath = ModelAtPathOf(modelGuid, ModelsAtTheirPaths(registry.GetAssetIndexSnapshot(), registry));
        AssetMetadata other{};
        if (!atPath.IsNull() && registry.TryGetAssetMetadata(atPath, other))
            model = std::move(other);
    }
    if (!model.Path.empty())
        return PathToUtf8(model.Path.OnDisk().filename());
    return "another model";
}

FlatMap<uint32_t, std::filesystem::path> WriteModelPictures(const std::filesystem::path& modelFilePath,
                                                            const GUID& modelGuid,
                                                            std::span<const EmbeddedImage> images,
                                                            AssetManager& assets,
                                                            FilesMadeByModel& made)
{
    FlatMap<uint32_t, std::filesystem::path> written;
    if (images.empty())
        return written;
    const std::filesystem::path folder = PictureFolder(modelFilePath);
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    AssetRegistry& registry = assets.GetRegistry();

    for (uint32_t index = 0; index < static_cast<uint32_t>(images.size()); ++index)
    {
        const EmbeddedImage& image = images[index];
        if (image.Data.Size() == 0)
            continue;

        ModelPictureFile file = ChooseModelPictureFile(modelFilePath, folder, modelGuid, index, image, registry, made);
        if (file.path.empty())
        {
            Logger::Log::Error("Model import: cannot write the embedded texture {} of '{}', because every name for it "
                               "in '{}' is taken, or the folder cannot be searched. Make the folder readable, then "
                               "import the model again.",
                               index, PathToUtf8(modelFilePath), PathToUtf8(folder));
            continue;
        }
        const std::string hash = PictureHashText(image.ContentHash);
        std::string recordedHash;
        bool write = file.use == PictureUse::New;
        bool recordHash = write || file.use == PictureUse::Take;
        if (file.use == PictureUse::Own)
        {
            if (!registry.TryGetMetaValue(file.path, kModelPictureHashMetaKey, recordedHash))
                recordedHash.clear();
            if (!FileSystem::IsNameTaken(file.path))
            {
                write = true;
                recordHash = true;
            }
            else if (recordedHash != hash)
            {
                // The file is written again only when it holds the bytes the model wrote, so a person's edit stays.
                const std::string fileHash = FileHashText(file.path);
                write = !recordedHash.empty() && fileHash == recordedHash;
                recordHash = write || fileHash == hash;
                if (!recordHash)
                    Logger::Log::Warning(
                        "Model import: '{}' keeps its picture and not the changed picture of '{}', because {}. To "
                        "take the model's picture, delete '{}', then place the model again: each material that uses "
                        "the file then shows the model's picture.",
                        PathToUtf8(file.path), PathToUtf8(modelFilePath.filename()),
                        fileHash.empty()         ? "the file cannot be read"
                        : recordedHash.empty()   ? "the project has no record of the picture that the model wrote"
                                                 : "the file changed after the model wrote it",
                        PathToUtf8(file.path.filename()));
            }
        }
        if (write && !FileSystem::ReplaceFileContents(
                         file.path, {reinterpret_cast<const char*>(image.Data.Data()), image.Data.Size()}))
        {
            // A file that still holds what the model wrote stays in use with its record; a new file is not there, so
            // no material refers to a cut picture.
            if (file.use == PictureUse::Own && !recordedHash.empty() && FileHashText(file.path) == recordedHash)
            {
                Logger::Log::Warning("Model import: '{}' keeps the earlier picture of '{}', because the changed "
                                     "picture cannot be written into it. Make the file writable (check it out), then "
                                     "place the model again.",
                                     PathToUtf8(file.path), PathToUtf8(modelFilePath.filename()));
                written.InsertOrAssign(index, file.path);
                continue;
            }
            Logger::Log::Error("Model import: cannot write the embedded texture '{}' of '{}'. Make its folder writable "
                               "and free space on its drive, then import the model again.",
                               PathToUtf8(file.path), PathToUtf8(modelFilePath));
            continue;
        }
        // The image goes first and the maker last, so a store that refuses the records leaves a file with no recorded
        // maker.
        if (file.use != PictureUse::Own)
            (void)registry.SetMetaValue(file.path, kModelPictureImageMetaKey, std::to_string(index));
        if (recordHash)
            (void)registry.SetMetaValue(file.path, kModelPictureHashMetaKey, hash);
        if (file.use != PictureUse::Own)
            (void)registry.SetMetaValue(file.path, kModelPictureMakerMetaKey,
                                        MakerIdOfModel(modelGuid, registry).ToString().c_str());
        if (!file.takenPath.empty())
            // A file of another model may hold the same bytes: the line names its maker, not a difference.
            Logger::Log::Info("Model import: '{}' is written for '{}' because '{}' is {}. Each model keeps its own "
                              "pictures; a material file that uses '{}' keeps it.",
                              PathToUtf8(file.path.filename()), PathToUtf8(modelFilePath.filename()),
                              PathToUtf8(file.takenPath.filename()),
                              file.takenBy.IsNull()
                                  ? std::string("another picture, which the project does not record as made from a "
                                                "model")
                                  : "the picture of '" + ModelFileName(file.takenBy, registry) + "'",
                              PathToUtf8(file.takenPath.filename()));
        // A re-export that changed the image's format writes a new file, and a material file keeps the file it uses.
        if (file.use == PictureUse::New)
        {
            for (const auto& [madeImage, madePath] : made.pictures)
            {
                if (madeImage == index)
                    Logger::Log::Info("Model import: '{}' is written for '{}' because its image is now a '{}' file. A "
                                      "material file that uses '{}' keeps that picture: to show the new picture, set "
                                      "'{}' in the material.",
                                      PathToUtf8(file.path.filename()), PathToUtf8(modelFilePath.filename()),
                                      LowerCaseExtension(file.path), PathToUtf8(madePath.filename()),
                                      PathToUtf8(file.path.filename()));
            }
        }
        written.InsertOrAssign(index, file.path);
    }
    return written;
}

// A model of AssetsRenamed: the GUID of its record, the GUID that its new path derives, and its new path.
struct RenamedModel
{
    GUID record;
    GUID newPathGuid;
    std::filesystem::path newPath;
};

// A record of a made file to write: the file, its key and the model that it now names.
struct MovedRecord
{
    std::filesystem::path file;
    const char* makerKey;
    const RenamedModel* model;
};

// Gives each record that names the GUID of a renamed model's old path (MakerIdOfModel) the GUID of its new path. One
// pass over the registry reads all the records before the first write, so a rename that gives one model the old path
// of another does not move a record twice.
static void MoveRecordsOfMadeFiles(std::span<const AssetRename> renamed, AssetRegistry& registry)
{
    FlatMap<GUID, RenamedModel> modelsByOldPathGuid;
    FlatMap<GUID, const RenamedModel*> modelsByRecord;
    for (const AssetRename& rename : renamed)
    {
        // The database brought the records of after the move with it.
        AssetMetadata metadata{};
        if (rename.IsFromDatabase || !registry.TryGetAssetMetadata(rename.Guid, metadata) ||
            metadata.Type != AssetType::Model)
            continue;
        // Null for a source that stores its GUIDs: the model keeps its GUID, and its records stay true.
        const GUID oldPathGuid = registry.GetDerivedAssetGUID(rename.OldPath);
        const GUID newPathGuid = registry.GetDerivedAssetGUID(rename.NewPath);
        if (!oldPathGuid.IsNull() && !newPathGuid.IsNull() && oldPathGuid != newPathGuid)
            modelsByOldPathGuid.InsertOrAssign(oldPathGuid, RenamedModel{rename.Guid, newPathGuid, rename.NewPath});
    }
    if (modelsByOldPathGuid.Empty())
        return;
    for (const auto& entry : modelsByOldPathGuid)
        modelsByRecord.InsertOrAssign(entry.second.record, &entry.second);
    // One snapshot for the models at their paths and for the records. It holds each renamed file at its new path.
    const Vector<AssetIndexRecord> snapshot = registry.GetAssetIndexSnapshot();
    const ModelsByPathGuid modelsAtPaths = ModelsAtTheirPaths(snapshot, registry);
    std::vector<MovedRecord> moved;
    for (const AssetIndexRecord& file : snapshot)
    {
        const char* makerKey = file.Type == AssetType::Material  ? kModelMaterialMakerMetaKey
                               : file.Type == AssetType::Texture ? kModelPictureMakerMetaKey
                                                                 : nullptr;
        const GUID maker = makerKey ? RecordedMaker(file.Path, makerKey, registry) : GUID::Null();
        if (maker.IsNull())
            continue;
        if (const RenamedModel* model = modelsByOldPathGuid.Find(maker))
        {
            moved.push_back({file.Path, makerKey, model});
            continue;
        }
        // A record that names the GUID the model holds in its session, or a GUID that leads to it, moves too, unless
        // another model stands at the path of that GUID.
        const RenamedModel* const* byRecord = modelsByRecord.Find(registry.ResolveRecordGuid(maker));
        if (byRecord && maker != (*byRecord)->newPathGuid)
        {
            const GUID atPath = ModelAtPathOf(maker, modelsAtPaths);
            if (atPath.IsNull() || atPath == (*byRecord)->record)
                moved.push_back({file.Path, makerKey, *byRecord});
        }
    }
    for (const MovedRecord& record : moved)
    {
        if (!registry.SetMetaValue(record.file, record.makerKey, record.model->newPathGuid.ToString().c_str()))
            Logger::Log::Warning("Assets: the project cannot record that '{}' belongs to '{}' after its rename, so a "
                                 "new model saved under the old name will use this file. Make the asset database "
                                 "writable, then rename the model again before you save another model under the old "
                                 "name.",
                                 PathToUtf8(record.file),
                                 PathToUtf8(record.model->newPath.filename()));
    }
}

EventSubscription KeepRecordsOfMadeFiles(AssetManager& assets)
{
    AssetRegistry& registry = assets.GetRegistry();
    return assets.AssetsRenamed.Subscribe([&registry](std::span<const AssetRename> renamed)
                                          { MoveRecordsOfMadeFiles(renamed, registry); });
}

} // namespace GameEngine::Editor
