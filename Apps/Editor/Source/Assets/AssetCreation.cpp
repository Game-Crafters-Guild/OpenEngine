#include "Assets/AssetCreation.h"
#include "Assets/ModelMaterialFiles.h"

#include "AssetCore/Asset.h"
#include "AssetCore/PathNormalization.h"
#include "UndoRedo/UndoRedoService.h"
#include "UndoRedo/CreateAssetFileCommand.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/MaterialAsset.h"
#include "Assets/ModelAsset.h"
#include "Assets/NavGridAsset.h"
#include "Assets/Textures/EmbeddedTextureUses.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Editor/Entities/EntityMaterialTextureAssign.h"
#include "Editor/Materials/MaterialFile.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Rendering/ModelMaterialBridge.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Core/Engine.h"
#include "Engine/Rendering/RenderServices.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "Pathfinding/PathfindingTypes.h"
#include "Platform/Capabilities.h"
#include "Types/FlatMap.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"
#include "SceneView/SceneViewNoticeOverlay.h"
#include "Editor/Vcs/EditorVcsProviderRegistry.h"
#include "VCSIntegration/IVCSIntegration.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>
#include <vector>

namespace GameEngine::Editor
{

namespace
{

// Session cache of ExportModelMaterials, keyed by model GUID for the editor's lifetime: a later drop
// of an exported model only binds its new parts. A .material deleted by hand is not exported again
// until the editor restarts.
struct ExportedMaterialMapping
{
    uint32_t materialIndex = 0; // the model's file material (slot) the file was written from
    GUID fileBackedGuid;        // from AssetRegistry after .material is on disk
};

// Binds each part of `modelGuid` that has no material of its own and whose submesh draws file
// material `materialIndex` to the file written for that slot. A slot that the model's slot table
// assigns keeps its parts following the assigned material.
void BindPartsToSlotFile(const std::vector<ECS::EntityHandle>& entities, ECS::World& world, const GUID& modelGuid,
                         const ModelAsset& model, std::span<const GUID> slotMaterials, uint32_t materialIndex,
                         const GUID& fileBackedGuid)
{
    if (model.GetMeshCount() == 0 || materialIndex >= slotMaterials.size() ||
        slotMaterials[materialIndex] != Engine::Renderer::ModelMaterialBridge::DeriveMaterialGuid(modelGuid, materialIndex))
        return;
    for (const auto& entity : entities)
    {
        const auto* mr = world.GetComponent<Components::MeshRenderer>(entity);
        if (!mr || !mr->materialAssetGuid.IsNull() || mr->modelAssetGuid.ToGuid() != modelGuid)
            continue;
        const uint32_t submesh = Engine::Renderer::ResolveSubmeshIndex(modelGuid, model, *mr);
        if (model.GetMesh(submesh).MaterialIndex != materialIndex)
            continue;
        Components::MeshRenderer updated = *mr;
        updated.materialAssetGuid.Set(fileBackedGuid);
        world.AddComponentImmediate(entity, updated);
    }
}

// An entry serves only the model at `modelPath` (NormalizePathForMap). A model id can move to another file: a new
// model at a renamed model's old path can hold the id that the renamed model had when it was exported.
struct ModelExportCacheEntry
{
    std::filesystem::path modelPath;
    std::vector<ExportedMaterialMapping> materials;
};

static std::mutex s_ExportCacheMutex;
static FlatMap<GUID, ModelExportCacheEntry> s_ExportCache;
// Counts forgets, under s_ExportCacheMutex: an export that saw one while it ran remembers nothing.
static uint64_t s_ExportCacheForgets = 0;

// Forgets the remembered files of the model `asset`, and of each model whose slot file is `asset`. It can run on the
// file watcher's thread: it only erases, under the mutex.
static void ForgetExportedMaterials(const GUID& asset)
{
    std::lock_guard<std::mutex> lk(s_ExportCacheMutex);
    ++s_ExportCacheForgets;
    s_ExportCache.EraseIf([&asset](const GUID& model, const ModelExportCacheEntry& entry) {
        return model == asset || std::ranges::any_of(entry.materials, [&asset](const ExportedMaterialMapping& mapping) {
                   return mapping.fileBackedGuid == asset;
               });
    });
}

} // namespace

ExportedMaterialsWatch WatchExportedMaterials(AssetManager& assets)
{
    // DropEvents: a deleted file raises AssetDestroyed, and a model unloaded, changed and loaded again raises no
    // AssetReloaded.
    // A rename keeps the id at the new path: a moved model's entry would serve a new model at its old path.
    return {AssetReloadInvalidator(assets.GetEventDispatcher(), AssetType::Model, ForgetExportedMaterials,
                                   AssetReloadInvalidator::EventSet::DropEvents),
            AssetReloadInvalidator(assets.GetEventDispatcher(), AssetType::Material, ForgetExportedMaterials,
                                   AssetReloadInvalidator::EventSet::DropEvents),
            assets.AssetsRenamed.Subscribe([](std::span<const AssetRename> renamed) {
                for (const AssetRename& rename : renamed)
                    ForgetExportedMaterials(rename.Guid);
            })};
}

namespace
{

// The title of the one-button notice that reports a failed create when no Scene View is on screen.
constexpr const char* kFailedCreateTitle = "Create failed";

constexpr const char* kFixNotAFolder = "Make the folder, or choose another one, then try again.";
constexpr const char* kEveryNameTaken = "every name for it is taken, or the folder cannot be searched";
constexpr const char* kFixEveryNameTaken =
    "Rename or remove some of those files, or make the folder readable, then try again.";
constexpr const char* kFixCannotWrite =
    "Make sure that you can write to the folder and that the disk has free space, then try again.";

// The one Log line of every failed create: "<label>: could not create "<name>" in <folder>: <reason>. <fix>".
void LogFailedCreate(std::string_view label, std::string_view name, const std::filesystem::path& folder,
                     std::string_view reason, std::string_view fix)
{
    std::string_view cause = TrimWhitespaceView(reason);
    while (cause.ends_with('.'))
        cause.remove_suffix(1);
    Logger::Log::Error("{}: could not create \"{}\" in {}: {}. {}", label, name, PathToNativeUtf8(folder), cause, fix);
}

// The system's reason for a folder that create_directories could not make, or the state of the path. The generic
// message reads as the C runtime's reason for a file ("permission denied").
std::string NotAFolderReason(const std::error_code& ec)
{
    return ec ? ec.default_error_condition().message() : std::string("it is not a folder");
}

} // namespace


// True when an item is at `path`, also a link without its target, or `reserved` holds it, in any letter case.
static bool IsPathTaken(const std::filesystem::path& path, std::span<const std::filesystem::path> reserved)
{
    if (FileSystem::IsNameTaken(path))
        return true;
    const std::string name = PathToUtf8(path);
    return std::ranges::any_of(reserved, [&name](const std::filesystem::path& other)
                               { return EqualsIgnoreCase(PathToUtf8(other), name); });
}

std::filesystem::path MakeNumberedFilePath(const std::filesystem::path& dir, const std::filesystem::path& fileName,
                                           std::span<const std::filesystem::path> reserved)
{
    constexpr int kLastNumber = 9999;
    std::filesystem::path candidate = (dir / fileName).lexically_normal();
    const std::filesystem::path stem = fileName.stem();
    const std::filesystem::path extension = fileName.extension();
    for (int number = 1; IsPathTaken(candidate, reserved); ++number)
    {
        if (number > kLastNumber)
            return {};
        std::filesystem::path numbered = stem;
        numbered += " (" + std::to_string(number) + ")";
        numbered += extension;
        candidate = (dir / numbered).lexically_normal();
    }
    return candidate;
}

bool CopyAsNewAsset(const std::filesystem::path& from, const std::filesystem::path& to, std::string* reason)
{
    // With no link in the copy, the date and the permissions below are those of the copy alone.
    if (!FileSystem::CopyTree(from, to, FileSystem::ExistingFiles::Refuse, FileSystem::Links::Follow, reason))
        return false;
    // On the web a copy has both already, and its main thread must not walk a folder.
    if (!Platform::SupportsSynchronousDirectoryWalk())
        return true;
    const std::filesystem::path target = FileSystem::ExtendedLengthPath(to);
    std::error_code ignored; // The copy is whole also when the system refuses one of these.
    for (const std::filesystem::path& file : std::filesystem::is_directory(target, ignored)
                                                 ? FileSystem::ListFilesUnder(target)
                                                 : std::vector<std::filesystem::path>{target})
    {
        std::filesystem::permissions(file, std::filesystem::perms::owner_write, std::filesystem::perm_options::add,
                                     ignored);
        std::filesystem::last_write_time(file, std::filesystem::file_time_type::clock::now(), ignored);
    }
    return true;
}

namespace
{
constexpr int kMostUniqueFiles = 4096;

// The path of the first file of a stem has no number: "Stem.ext", "Stem1.ext" and on.
std::filesystem::path UniqueCandidate(const std::filesystem::path& dir, const std::string& baseStem,
                                      const std::string& extensionWithDot, int number)
{
    const std::string stem = number == 0 ? baseStem : baseStem + std::to_string(number);
    return (dir / PathFromUtf8(stem + extensionWithDot)).lexically_normal();
}
} // namespace

std::filesystem::path MakeUniqueFilePath(const std::filesystem::path& dir,
                                         const std::string& baseStem,
                                         const std::string& extensionWithDot)
{
    for (int number = 0; number < kMostUniqueFiles; ++number)
    {
        const std::filesystem::path candidate = UniqueCandidate(dir, baseStem, extensionWithDot, number);
        if (!FileSystem::IsNameTaken(candidate))
            return candidate;
    }
    return {};
}

std::filesystem::path CreateUniqueFile(const std::filesystem::path& dir, const std::string& baseStem,
                                       const std::string& extensionWithDot, std::error_code& error)
{
    for (int number = 0; number < kMostUniqueFiles; ++number)
    {
        std::filesystem::path candidate = UniqueCandidate(dir, baseStem, extensionWithDot, number);
        if (FileSystem::CreateNewFile(candidate, error))
            return candidate;
        if (error != std::errc::file_exists)
            return {};
    }
    return {};
}

void RecordCreatedFiles(const std::string& undoLabel, std::vector<std::filesystem::path> files, UndoRedoService* undo,
                        AssetManager* assets)
{
    if (undo)
        undo->CommitAlreadyApplied(std::make_unique<CreateAssetFileCommand>(undoLabel, std::move(files), assets));
}

AssetFileResult CreateAssetFile(const std::filesystem::path& dir,
                                const std::string& baseName,
                                const std::string& extension,
                                const std::function<std::string(const std::string& resolvedStem)>& contentFn,
                                const std::string& undoLabel,
                                UndoRedoService* undo,
                                AssetManager* assets)
{
    if (dir.empty())
        return {};

    std::error_code makeError;
    std::filesystem::create_directories(dir, makeError);
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec))
    {
        LogFailedCreate(undoLabel, baseName + extension, dir, NotAFolderReason(makeError), kFixNotAFolder);
        return {};
    }

    const std::filesystem::path target = MakeUniqueFilePath(dir, baseName, extension);
    if (target.empty())
    {
        LogFailedCreate(undoLabel, baseName + extension, dir, kEveryNameTaken, kFixEveryNameTaken);
        return {};
    }

    // The file is written before the step is recorded, so a create that writes nothing is no undo step.
    std::string reason;
    if (!FileSystem::ReplaceFileContents(target, contentFn(target.stem().string()), &reason))
    {
        LogFailedCreate(undoLabel, PathToUtf8(target.filename()), dir, reason, kFixCannotWrite);
        return {};
    }
    RecordCreatedFiles(undoLabel, {target}, undo, assets);

    if (assets)
    {
        try
        {
            (void)assets->RegisterCreatedFile(target);
        }
        catch (...)
        {
        }
    }

    // Wake the VCS poll so the new file shows up in the panel on the next
    // tick instead of waiting for the next polling interval.
    if (auto* vcs = Editor::EditorVcsProviderRegistry::Get().ActiveIntegration())
        vcs->RefreshStatus();

    return {target};
}

AssetFileResult CreateFolder(const std::filesystem::path& dir, std::string_view baseName, std::string_view label)
{
    if (dir.empty())
        return {};

    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec))
    {
        LogFailedCreate(label, baseName, dir, "it is not a folder", "Choose another folder, then try again.");
        return {};
    }

    // The second folder is "<baseName> (2)", then "(3)" and on.
    constexpr int kLastNumber = 1023;
    std::filesystem::path target;
    for (int number = 1; number <= kLastNumber && target.empty(); ++number)
    {
        const std::filesystem::path candidate =
            number == 1 ? dir / baseName : dir / (std::string(baseName) + " (" + std::to_string(number) + ")");
        if (!std::filesystem::exists(candidate, ec))
            target = candidate;
    }
    if (target.empty())
    {
        LogFailedCreate(label, baseName, dir, "every name for it is taken",
                        "Rename or remove some of those folders, then try again.");
        return {};
    }

    if (!std::filesystem::create_directory(target, ec))
    {
        LogFailedCreate(label, PathToUtf8(target.filename()), dir, ec.default_error_condition().message(),
                        "Make sure that you can write to the folder, then try again.");
        return {};
    }
    return {target};
}

std::string DescribeFailedCreate(std::string_view what, const std::filesystem::path& folder)
{
    return std::string(what) + " was not created in the folder \"" + PathToUtf8(folder.filename()) +
           "\". The Log has the details.";
}

void ReportFailedCreate(std::string_view what, const std::filesystem::path& folder)
{
    ShowSceneViewNoticeOrDialog(kFailedCreateTitle, DescribeFailedCreate(what, folder));
}

AssetFileResult CreateDefaultMaterialFile(const std::filesystem::path& dir,
                                          const std::string& baseName,
                                          UndoRedoService* undo,
                                          AssetManager* assets)
{
    return CreateAssetFile(dir, baseName, ".material",
        [](const std::string& name) {
            return SerializeMaterialDocument(MaterialDocument::CreateDefaultPBR(name)).dump(2) + "\n";
        },
        "Create Material", undo, assets);
}

AssetFileResult CreateDefaultNavGridFile(const std::filesystem::path& dir,
                                         const std::string& baseName,
                                         UndoRedoService* undo,
                                         AssetManager* assets)
{
    if (dir.empty())
        return {};

    constexpr const char* kLabel = "Create Navigation Grid";
    const std::string name = baseName + ".navgrid";
    std::error_code makeError;
    std::filesystem::create_directories(dir, makeError);
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec))
    {
        LogFailedCreate(kLabel, name, dir, NotAFolderReason(makeError), kFixNotAFolder);
        return {};
    }

    const std::filesystem::path target = MakeUniqueFilePath(dir, baseName, ".navgrid");
    if (target.empty())
    {
        LogFailedCreate(kLabel, name, dir, kEveryNameTaken, kFixEveryNameTaken);
        return {};
    }

    // Write a default binary navgrid with default GridSettings and zeroed cost/blocked data.
    Pathfinding::GridSettings settings;
    const uint32_t cellCount = settings.Width * settings.Depth;
    std::vector<float32> costs(cellCount, 1.0f);
    std::vector<uint8> blocked(cellCount, 0);

    std::string reason;
    if (!NavGridAsset::SaveToFile(target, settings, costs.data(), blocked.data(), cellCount, reason))
    {
        LogFailedCreate(kLabel, PathToUtf8(target.filename()), dir, reason, kFixCannotWrite);
        return {};
    }

    // Undo support for binary files is not trivial; skip undo for now.
    (void)undo;

    if (assets)
    {
        try
        {
            (void)assets->RegisterCreatedFile(target);
        }
        catch (...)
        {
        }
    }

    return {target};
}

// Rewrite "__embedded:N" texture references in a MaterialDocument to point
// to extracted texture asset GUIDs so RegisterMaterialFromDocument can resolve them.
static void RewriteEmbeddedTexturePaths(
    MaterialDocument& doc,
    const FlatMap<uint32, std::filesystem::path>& extractedTextures,
    AssetRegistry& registry)
{
    for (auto& [slot, texRef] : doc.textures)
    {
        const std::optional<uint32> imageIndex = EmbeddedImageIndex(texRef);
        if (!imageIndex)
            continue;

        const std::filesystem::path* extractedPath = extractedTextures.Find(*imageIndex);
        if (!extractedPath)
            continue;

        // RegisterAssetByPath registers the extracted file when nothing has yet
        // and resolves it in one step: a raw GetAssetGUID finds nothing for an
        // unregistered path, and the reference would stay on its __embedded:N
        // placeholder.
        const auto registered = registry.RegisterAssetByPath(*extractedPath);
        const GUID texGuid = registered.IsOk() ? registered.Value() : GUID::Null();
        if (!texGuid.IsNull())
            texRef = texGuid.ToString();
    }
}

// The first model of this session that took each material file with no recorded maker, or a null id once the log
// has named the file. The key is the file's absolute path (NormalizePathForMap): a derived id is the same for the same
// path in each project, so it would carry one project's note into another.
static std::mutex s_UnrecordedFileTakersMutex;
static FlatMap<std::string, GUID> s_UnrecordedFileTakers;

// Says once per file and session that a second model takes the material file `filePath`, which has no recorded maker.
static void NoteSharedFileWithoutMaker(const std::filesystem::path& filePath, const GUID& modelGuid,
                                       const std::filesystem::path& modelFilePath, const AssetRegistry& registry)
{
    const std::string fileKey = PathToUtf8(AssetPaths::NormalizePathForMap(filePath));
    GUID firstModel;
    {
        std::lock_guard<std::mutex> lk(s_UnrecordedFileTakersMutex);
        GUID* taker = s_UnrecordedFileTakers.Find(fileKey);
        if (!taker)
        {
            s_UnrecordedFileTakers.InsertOrAssign(fileKey, modelGuid);
            return;
        }
        if (taker->IsNull() || *taker == modelGuid)
            return;
        firstModel = *taker;
        *taker = GUID::Null();
    }
    Logger::Log::Info("Model import: '{}' and '{}' share '{}', because the project does not record which model made "
                      "it. To give '{}' its own material, select its parts and press New Material in the Mesh "
                      "Renderer, or set another .material file in its Material field.",
                      ModelFileName(MakerIdOfModel(firstModel, registry), registry),
                      PathToUtf8(modelFilePath.filename()), PathToUtf8(filePath), PathToUtf8(modelFilePath.filename()));
}

// Reads an existing .material file once and points its "__embedded:N" texture references at the extracted textures,
// keyed by N. The other contents of the file stay as the author wrote them. Returns the document that the file holds
// after the call, or nothing when the file cannot be read or does not load; the log names each case.
static std::optional<MaterialDocument> PointMaterialFileAtExtractedTextures(
    const std::filesystem::path& materialPath,
    const FlatMap<uint32, std::filesystem::path>& extractedTextures,
    AssetManager& assets)
{
    std::vector<std::uint8_t> bytes;
    if (!MaterialRows::ReadMaterialFileSnapshot(materialPath, bytes))
    {
        Logger::Log::Warning("Model import: cannot read '{}', so the file stays as it is. Check that no other program "
                             "holds the file, then place the model again.",
                             PathToUtf8(materialPath));
        return std::nullopt;
    }
    MaterialAsset file(GUID::Null(), materialPath);
    // The load finds the textures that the file names by path.
    const AssetManager::ScopedThreadAssetManager loading(&assets);
    if (!file.LoadFromData(std::span<const uint8>(bytes.data(), bytes.size())))
    {
        Logger::Log::Warning("Model import: '{}' does not load as a material, so the file stays as it is. Fix the file "
                             "in a text editor, then place the model again.",
                             PathToUtf8(materialPath));
        return std::nullopt;
    }
    const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    if (text.find(kEmbeddedTexturePrefix) == std::string_view::npos)
        return file.GetDocument();

    // WriteMaterialEdit writes a file that is not a JSON object whole, so such a file is not written.
    if (!TrimWhitespaceView(text).starts_with('{'))
    {
        Logger::Log::Warning("Model import: '{}' is not a JSON material file, so its embedded texture references stay. "
                             "Point them at texture files in a text editor.",
                             PathToUtf8(materialPath));
        return file.GetDocument();
    }

    MaterialDocument edited = file.GetDocument();
    RewriteEmbeddedTexturePaths(edited, extractedTextures, assets.GetRegistry());
    for (const auto& [slot, texRef] : edited.textures)
    {
        if (texRef.starts_with(kEmbeddedTexturePrefix))
            Logger::Log::Warning("Model import: the texture '{}' of '{}' stays '{}' because no texture was extracted for "
                                 "it from the model. Assign a texture to the slot in the material's inspector.",
                                 slot, PathToUtf8(materialPath), texRef);
    }
    if (edited.textures == file.GetDocument().textures)
        return edited;
    if (!MaterialRows::WriteMaterialEdit(file, edited))
        return file.GetDocument();
    return edited;
}

void ExportModelMaterials(const std::filesystem::path& modelFilePath,
                          const GUID& modelGuid,
                          const std::vector<ECS::EntityHandle>& entities,
                          ECS::World& world,
                          AssetManager& assets)
{
    using Clock = std::chrono::high_resolution_clock;
    const auto tStart = Clock::now();
    auto msElapsed = [](Clock::time_point t) {
        return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
    };

    auto asset = assets.GetAsset(modelGuid);
    if (!asset)
        asset = assets.LoadAssetAsync(modelGuid, AssetLoadPriority::High).get();
    auto* modelAsset = dynamic_cast<ModelAsset*>(asset.get());
    if (!modelAsset || !modelAsset->IsLoaded())
        return;
    const std::vector<GUID> slotMaterials = Engine::Renderer::ResolveModelSlotMaterials(modelGuid, *modelAsset);

    // Fast path: a model exported this session skips the disk work and only binds its new parts. The entry is copied
    // out, so no call below runs under the mutex that ForgetExportedMaterials takes on the file watcher's thread.
    uint64_t forgetsAtStart = 0;
    std::optional<ModelExportCacheEntry> remembered;
    {
        std::lock_guard<std::mutex> lk(s_ExportCacheMutex);
        forgetsAtStart = s_ExportCacheForgets;
        if (const ModelExportCacheEntry* found = s_ExportCache.Find(modelGuid);
            found && found->modelPath == AssetPaths::NormalizePathForMap(modelFilePath))
            remembered = *found;
    }
    if (remembered)
    {
        auto& registry = assets.GetRegistry();
        for (const auto& mapping : remembered->materials)
        {
            // Re-assert provenance in the fast path. The durable SQLite
            // row may have been wiped (cache rebuild after a v5->v6
            // schema bump, manual delete of AssetDbCache.sqlite) while
            // the in-process s_ExportCache survives — re-running the
            // idempotent RegisterProvenance call here keeps the durable
            // row in sync with the session cache. The wrapper validates
            // both GUIDs are registered, so a mapping with a missing
            // file-backed asset (file deleted off-disk between runs)
            // fails silently rather than persisting a dangling row.
            (void)registry.RegisterProvenance(mapping.fileBackedGuid, modelGuid, "ExportModelMaterials");
            BindPartsToSlotFile(entities, world, modelGuid, *modelAsset, slotMaterials, mapping.materialIndex,
                                mapping.fileBackedGuid);
        }
        Logger::Log::Trace("[ModelLoad] ExportModelMaterials '{}': TOTAL {:.1f}ms (cached, swap-only)",
                           modelFilePath.filename().string(), msElapsed(tStart));
        return;
    }

    const auto tConvert = Clock::now();
    auto convertedMats = Engine::Renderer::ModelMaterialBridge::ConvertAll(
        modelGuid, modelAsset->GetMaterials());
    const double convertMs = msElapsed(tConvert);
    if (convertedMats.empty())
        return;

    // The files that the project records this model made, listed once for all its images and slots.
    FilesMadeByModel madeByModel;

    // Each embedded image goes to a picture file of this model, so .material files can reference it.
    const auto tExtract = Clock::now();
    auto extractedTextures =
        WriteModelPictures(modelFilePath, modelGuid, modelAsset->GetEmbeddedImages(), assets, madeByModel);
    const double extractMs = msElapsed(tExtract);
    std::error_code ec;

    // Register extracted textures with the asset system. Also record
    // importer-time provenance back to the model — the model.glb produced
    // these texture files during WriteModelPictures.
    const auto tTexReg = Clock::now();
    auto& registry = assets.GetRegistry();
    for (const auto& [idx, texPath] : extractedTextures)
    {
        // Single register-and-resolve entry point; the RegisterAsset + raw
        // GetAssetGUID pair it replaces performed the same sequence.
        const GUID texGuid = assets.ResolveAssetGuid(texPath);
        if (!texGuid.IsNull())
            (void)registry.RegisterProvenance(texGuid, modelGuid, "ExportModelMaterials");
    }
    const double texRegMs = msElapsed(tTexReg);

    double matReadWriteMs = 0.0;
    double matRegMs = 0.0;
    double matFileRegMs = 0.0;
    double entityUpdateMs = 0.0;

    // Collected to populate the session cache once all materials have been
    // successfully exported. Partial populations are discarded — the next
    // call will retry the full export.
    std::vector<ExportedMaterialMapping> successfulMappings;
    successfulMappings.reserve(convertedMats.size());
    bool exportFullySucceeded = true;

    for (auto& cm : convertedMats)
    {
        const ImportedMaterialData& importedMaterial = modelAsset->GetMaterial(cm.materialIndex);
        const ModelMaterialFile file = ChooseModelMaterialFile(modelFilePath, modelGuid, cm.materialIndex,
                                                               importedMaterial, assets, madeByModel);
        const std::filesystem::path& matPath = file.path;
        // Save original document before rewriting paths — needed for
        // ResolveEmbeddedTextures which expects __embedded__:N references.
        const MaterialDocument originalDoc = cm.document;

        // An existing file belongs to the author: only its embedded texture references change, and the renderer gets
        // what the file holds. The file is read at most once here, and only when the model has extracted textures or
        // the renderer needs the file's document.
        const auto tWrite = Clock::now();
        const bool fileExisted = FileSystem::IsNameTaken(matPath);
        std::optional<MaterialDocument> fileDocument;
        if (fileExisted)
        {
            if (!extractedTextures.Empty())
                fileDocument = PointMaterialFileAtExtractedTextures(matPath, extractedTextures, assets);
        }
        else
        {
            RewriteEmbeddedTexturePaths(cm.document, extractedTextures, registry);
            // The folder is made only for a file written into it: a model that keeps a file in another folder leaves
            // no empty folder beside it.
            const std::filesystem::path folder = matPath.parent_path();
            std::error_code makeError;
            std::filesystem::create_directories(folder, makeError);
            if (!std::filesystem::is_directory(folder, ec))
                Logger::Log::Error("Model import: cannot make the folder '{}' for the material '{}' of '{}': {}. If "
                                   "a file has that name, rename or move it. Then place the model again.",
                                   PathToUtf8(folder), PathToUtf8(matPath.filename()), PathToUtf8(modelFilePath),
                                   NotAFolderReason(makeError));
            else if (!FileSystem::ReplaceFileContents(matPath, SerializeMaterialDocumentForSave(cm.document) + "\n"))
                Logger::Log::Error("Model import: cannot write the material '{}' of '{}'. Make its folder writable "
                                   "and free space on its drive, then place the model again.",
                                   PathToUtf8(matPath), PathToUtf8(modelFilePath));
            else
            {
                // The project records the model and the slot, so a clone or a rebuilt cache finds the file again. The
                // slot goes first: a store that refuses the records (a read-only package) leaves a file with no
                // recorded maker.
                const std::string_view importedName = importedMaterial.Name.c_str();
                if (SlotRecordedByIndex(importedName))
                    (void)registry.SetMetaValue(matPath, kModelMaterialIndexMetaKey, std::to_string(cm.materialIndex));
                else
                    (void)registry.SetMetaValue(matPath, kModelMaterialNameMetaKey, std::string(importedName));
                (void)registry.SetMetaValue(matPath, kModelMaterialMakerMetaKey,
                                            MakerIdOfModel(modelGuid, registry).ToString().c_str());
                if (!file.takenPath.empty())
                    Logger::Log::Info("Model import: '{}' is made for '{}' because '{}' was made from '{}'. Each "
                                      "model keeps its own material.",
                                      PathToUtf8(matPath), PathToUtf8(modelFilePath.filename()),
                                      PathToUtf8(file.takenPath.filename()), ModelFileName(file.takenBy, registry));
            }
        }
        matReadWriteMs += msElapsed(tWrite);

        const auto tMatFileReg = Clock::now();
        const GUID fileMatGuid = fileExisted ? assets.ResolveAssetGuid(matPath) : assets.RegisterCreatedFile(matPath);
        matFileRegMs += msElapsed(tMatFileReg);
        if (fileMatGuid.IsNull())
        {
            exportFullySucceeded = false;
            continue;
        }

        successfulMappings.push_back({cm.materialIndex, fileMatGuid});
        if (file.unrecorded)
            NoteSharedFileWithoutMaker(matPath, modelGuid, modelFilePath, registry);

        // Record importer-time provenance: model.glb -> material_X.material.
        // Durable lineage for delete-confirm UX, reimport flow, asset-panel
        // "produced by X" badges. Idempotent (INSERT OR REPLACE) so re-running
        // ExportModelMaterials on the same model overwrites the row.
        (void)registry.RegisterProvenance(fileMatGuid, modelGuid, "ExportModelMaterials");

        // Register the file-backed material with the renderer so the entity
        // renders correctly immediately after it is bound to the file.
        if (auto* rs = EngineCore::GetInstance().GetRenderServices())
        {
            if (!rs->Materials().Registry().Find(fileMatGuid))
            {
                if (fileExisted && extractedTextures.Empty())
                {
                    const auto tRead = Clock::now();
                    fileDocument = PointMaterialFileAtExtractedTextures(matPath, extractedTextures, assets);
                    matReadWriteMs += msElapsed(tRead);
                }
                // A file that cannot be read or loaded shows the model's own material.
                const MaterialDocument& shown = fileDocument ? *fileDocument : cm.document;
                const MaterialDocument& placeholders = fileDocument ? *fileDocument : originalDoc;
                const auto tReg = Clock::now();
                auto* mat = rs->RegisterAndPrewarmMaterial(fileMatGuid, shown);
                // Bind the "__embedded:N" references that remain through the upload path of CreateFromModel:
                // RegisterAndPrewarmMaterial resolves only texture ids.
                rs->Textures().ResolveEmbeddedTextures(mat, placeholders, modelGuid,
                                            modelAsset->GetEmbeddedImages());
                matRegMs += msElapsed(tReg);
            }
        }

        const auto tEntity = Clock::now();
        BindPartsToSlotFile(entities, world, modelGuid, *modelAsset, slotMaterials, cm.materialIndex, fileMatGuid);
        entityUpdateMs += msElapsed(tEntity);
    }

    // Cache only a full export: after a partial one, some parts keep no material (they follow
    // the model) and the next call runs the whole export again.
    if (exportFullySucceeded && successfulMappings.size() == convertedMats.size())
    {
        std::lock_guard<std::mutex> lk(s_ExportCacheMutex);
        if (s_ExportCacheForgets == forgetsAtStart)
            s_ExportCache.InsertOrAssign(
                modelGuid,
                ModelExportCacheEntry{AssetPaths::NormalizePathForMap(modelFilePath), std::move(successfulMappings)});
    }

    Logger::Log::Info(
        "[ModelLoad] ExportModelMaterials '{}': TOTAL {:.1f}ms | convert {:.1f}ms | extractTex {:.1f}ms | texReg {:.1f}ms | matReadWrite {:.1f}ms | matFileReg {:.1f}ms | matRegister {:.1f}ms | entityUpdate {:.1f}ms",
        modelFilePath.filename().string(), msElapsed(tStart),
        convertMs, extractMs, texRegMs, matReadWriteMs, matFileRegMs, matRegMs, entityUpdateMs);
}

} // namespace GameEngine::Editor
