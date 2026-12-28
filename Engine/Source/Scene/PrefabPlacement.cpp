#include "Scene/PrefabPlacement.h"

#include "AssetCore/PathNormalization.h"
#include "Components/Hierarchy.h"
#include "Components/PrefabInstance.h"
#include "Components/SceneLostPrefab.h"
#include "Components/SceneEntityTag.h"
#include "ECS/ClonePlan.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "Logger/Logger.h"
#include "Scene/HierarchyPlaces.h"
#include "Scene/LostPartParent.h"
#include "Scene/LostPrefab.h"
#include "Scene/PrefabLibrary.h"
#include "Scene/PrefabOverrideRecords.h"
#include "Scene/PrefabOverrideWriter.h"
#include "Scene/SceneAssetResolver.h"
#include "Scene/SceneMarkupComponents.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>

namespace GameEngine::Scene
{

PrefabPlacement::PrefabPlacement(ECS::World& targetWorld, const SceneLoadOptions& loadOptions,
                                 SceneDegradation* loadDegradation)
    : world(targetWorld), options(loadOptions), degradation(loadDegradation)
{
}

PrefabPlacement::~PrefabPlacement() = default;

static ECS::EntityHandle FindMember(const PlacedPrefab& placed, std::string_view address)
{
    for (const auto& [memberAddress, h] : placed.members)
    {
        if (memberAddress == address)
            return h;
    }
    return {};
}

static bool PlacePrefab(PrefabPlacement& placement, ParsedPrefab& prefab, const std::string& instancePath,
                        PlacedPrefab& out, const LoadFailure& failure);

// The prefab file at `path`, read and checked. Null, with the failure recorded, when it does not parse
// or is not valid.
static std::shared_ptr<const SceneDoc> ReadPrefabFile(const std::filesystem::path& path,
                                                      const SceneReadOptions& options,
                                                      const std::string& text, const LoadFailure& failure)
{
    auto doc = std::make_shared<SceneDoc>();
    int errorLine = 0;
    std::string error;
    std::filesystem::path errorFile = path;
    if (!ParseDocument(path, text, *doc, &error, &errorLine) ||
        !ExpandDocumentIncludes(path, options, *doc, &error, &errorFile, &errorLine) ||
        !ValidateDocument(*doc, &error, &errorLine))
    {
        failure.Fail(errorFile, errorLine, std::move(error));
        return nullptr;
    }
    return doc;
}

// The path of the prefab that `section` places. In a load, the path that the read resolved: a second
// resolve can name another file.
static std::filesystem::path PrefabPathOf(const PrefabPlacement& placement, const SceneReadContext& ownerCtx,
                                          const std::filesystem::path& ownerFile, const SceneDoc& ownerDoc,
                                          const SceneDoc::PrefabInstanceSection& section)
{
    if (placement.files)
        return ownerDoc.resolvedResourcePaths.Find(section.sourceResourceId)->lexically_normal();
    return ResolveResourcePath(ownerCtx, ownerFile, ownerDoc.resources.at(section.sourceResourceId)).lexically_normal();
}

// The prefab the [prefab] section `section` of `ownerFile` places, once per load: from the load's
// document, or read from its file when the placement has no document. Null, with the failure recorded,
// when the file cannot be read, does not parse, or is not a prefab.
static ParsedPrefab* ReadPrefab(PrefabPlacement& placement, const SceneReadContext& ownerCtx,
                                const std::filesystem::path& ownerFile, const SceneDoc& ownerDoc,
                                const SceneDoc::PrefabInstanceSection& section, const LoadFailure& failure)
{
    const SceneDoc::Resource& resource = ownerDoc.resources.at(section.sourceResourceId);
    const std::filesystem::path path = PrefabPathOf(placement, ownerCtx, ownerFile, ownerDoc, section);
    const std::string key = PathToUtf8(path);
    if (auto* found = placement.parsedByPath.Find(key))
        return found->get();

    auto parsed = std::make_unique<ParsedPrefab>();
    parsed->path = path;
    std::string text;
    if (placement.files)
    {
        if (const auto* source = placement.files->Sources.Find(key))
            parsed->doc = *source;
    }
    else if (!path.empty() && ReadTextFile(path, text))
    {
        parsed->doc = ReadPrefabFile(path, placement.options.Read, text, failure);
        if (!parsed->doc)
            return nullptr;
    }
    if (!parsed->doc)
    {
        ReportUnreadableResource("Prefab", resource, path, placement.options.Read.ProjectRoot, ownerFile,
                                 section.headerLine, failure.message, failure.file, failure.line);
        return nullptr;
    }
    if (!parsed->doc->isPrefab)
    {
        failure.Fail(ownerFile, section.headerLine, NotAPrefabMessage(section));
        return nullptr;
    }
    if (placement.options.Read.AssetResolver)
        placement.options.Read.AssetResolver->ForgetReferencesFoundByPath(parsed->path);
    parsed->ctx = MakeDocumentLoadContext(placement.world, parsed->path, *parsed->doc, placement.options);
    return placement.parsedByPath.InsertOrAssign(key, std::move(parsed)).get();
}

static void AddFileOnce(std::vector<std::filesystem::path>& files, const std::filesystem::path& file)
{
    if (std::find(files.begin(), files.end(), file) == files.end())
        files.push_back(file);
}

// Places the prefab the section names at `instancePath` from its file's text and marks its root
// with the source.
static bool PlaceInstanceFromText(PrefabPlacement& placement, const SceneReadContext& ownerCtx,
                                  const std::filesystem::path& ownerFile, const SceneDoc& ownerDoc,
                                  const SceneDoc::PrefabInstanceSection& section, const std::string& instancePath,
                                  PlacedPrefab& out, const LoadFailure& failure)
{
    ParsedPrefab* prefab = ReadPrefab(placement, ownerCtx, ownerFile, ownerDoc, section, failure);
    if (!prefab)
    {
        if (placement.buildLog)
            AddFileOnce(placement.buildLog->files, PrefabPathOf(placement, ownerCtx, ownerFile, ownerDoc, section));
        return false;
    }

    if (std::find(placement.chain.begin(), placement.chain.end(), prefab->path) != placement.chain.end())
        return failure.Fail(ownerFile, section.headerLine, PrefabCycleMessage(placement.chain, prefab->path, section));

    if (placement.buildLog)
    {
        std::vector<std::filesystem::path>& files = placement.buildLog->files;
        AddFileOnce(files, prefab->path);
        for (const std::filesystem::path& included : prefab->doc->includedFiles)
            AddFileOnce(files, included);
        prefab->ctx.MissingAssetFiles = &placement.buildLog->missingAssetFiles;
    }
    placement.chain.push_back(prefab->path);
    const bool placed = PlacePrefab(placement, *prefab, instancePath, out, failure);
    placement.chain.pop_back();
    prefab->ctx.MissingAssetFiles = nullptr;
    if (!placed)
        return false;

    Components::PrefabInstance marker{};
    AssetReference source;
    if (TryResolveResourceIdToAssetReference(ownerCtx, section.sourceResourceId, source, nullptr))
        marker.Source = source.guid;
    placement.world.AddComponentImmediate(out.root, marker);
    return true;
}

static PrefabLibrary& LibraryOf(PrefabPlacement& placement)
{
    if (!placement.library)
    {
        placement.ownedLibrary = std::make_unique<PrefabLibrary>();
        placement.library = placement.ownedLibrary.get();
    }
    return *placement.library;
}

// Builds the template of the prefab at `path` (which `section` names) into the library: a new
// generation when the prefab is resident. `knownSource` is the prefab's asset GUID, or null. On
// failure: records the failure, leaves nothing of the build in the library world, returns null.
static const PrefabTemplate* BuildTemplate(PrefabPlacement& placement, const SceneReadContext& ownerCtx,
                                           const std::filesystem::path& ownerFile, const SceneDoc& ownerDoc,
                                           const SceneDoc::PrefabInstanceSection& section,
                                           const std::filesystem::path& path, const GUID& knownSource,
                                           const LoadFailure& failure)
{
    PrefabLibrary& library = LibraryOf(placement);
    if (!placement.templateBuild)
    {
        placement.templateBuild =
            std::make_unique<PrefabPlacement>(library.GetWorld(), placement.options, nullptr);
        placement.templateBuild->writesSceneTags = false;
        placement.templateBuild->files = placement.files;
    }
    PrefabPlacement& build = *placement.templateBuild;
    SceneDegradation rows;
    TemplateBuildLog log;
    build.degradation = &rows;
    build.buildLog = &log;
    PlacedPrefab placed;
    const bool built = PlaceInstanceFromText(build, ownerCtx, ownerFile, ownerDoc, section, std::string(), placed,
                                             failure);
    build.degradation = nullptr;
    build.buildLog = nullptr;

    ECS::World& libraryWorld = library.GetWorld();
    if (!built)
    {
        for (const ECS::EntityHandle h : log.entities)
        {
            if (libraryWorld.IsValid(h))
                libraryWorld.DestroyEntityImmediate(h);
        }
        library.WaitForFiles(path, log.files);
        return nullptr;
    }

    PrefabTemplate prefab;
    prefab.Path = path;
    if (const auto* marker = libraryWorld.GetComponent<Components::PrefabInstance>(placed.root))
    {
        prefab.Source = knownSource.IsNull() ? marker->Source : knownSource;
        Components::PrefabInstance known = *marker;
        known.Source = prefab.Source;
        libraryWorld.AddComponentImmediate(placed.root, known);
    }
    prefab.DisplacedParts = FindDisplacedParts(libraryWorld, placed.members);
    prefab.Entities.reserve(placed.members.size());
    prefab.Addresses.reserve(placed.members.size());
    prefab.Origins.reserve(placed.members.size());
    for (auto& [address, h] : placed.members)
    {
        const auto created = std::find(log.entities.begin(), log.entities.end(), h);
        assert(created != log.entities.end() && "Every template entity is created by its build");
        prefab.Addresses.push_back(std::move(address));
        prefab.Entities.push_back(h);
        prefab.Origins.push_back(log.origins[static_cast<std::size_t>(created - log.entities.begin())]);
    }
    for (SceneDegradation::Skip& skip : rows.skips)
    {
        const auto it = std::find(prefab.Entities.begin(), prefab.Entities.end(), skip.entityHandle);
        const std::int32_t index =
            it == prefab.Entities.end() ? -1 : static_cast<std::int32_t>(it - prefab.Entities.begin());
        prefab.Rows.push_back(PrefabTemplate::Row{std::move(skip), index});
    }
    prefab.Files = std::move(log.files);
    for (const std::filesystem::path& missing : log.missingAssetFiles)
        AddFileOnce(prefab.Files, missing);
    const auto* nameSchema = SceneSchemaRegistry::Find("Name");
    prefab.RootTakesFallbackName = nameSchema && !nameSchema->IsPresent(libraryWorld, placed.root);
    return &library.Insert(std::move(prefab));
}

// The template of the prefab `section` places: the resident one, or one built from the prefab's
// text the first time the library meets it.
static const PrefabTemplate* ResolveTemplate(PrefabPlacement& placement, const SceneReadContext& ownerCtx,
                                             const std::filesystem::path& ownerFile, const SceneDoc& ownerDoc,
                                             const SceneDoc::PrefabInstanceSection& section,
                                             const LoadFailure& failure)
{
    const std::filesystem::path path = PrefabPathOf(placement, ownerCtx, ownerFile, ownerDoc, section);
    if (const PrefabTemplate* resident = LibraryOf(placement).FindByPath(path))
        return resident;
    return BuildTemplate(placement, ownerCtx, ownerFile, ownerDoc, section, path, GUID::Null(), failure);
}

static bool FailForUnregisteredComponent(const PrefabTemplate& prefab, const LoadFailure& failure)
{
    return failure.Fail(prefab.Path, 0,
                        "the type of a component of this prefab is not registered. Rebuild its game module, or save "
                        "the prefab again if the module no longer has the component. Then open the scene again.");
}

bool ResolveInstanceEntityCount(PrefabPlacement& placement, const SceneReadContext& ownerContext,
                                const std::filesystem::path& ownerFile, const SceneDoc& ownerDoc,
                                const SceneDoc::PrefabInstanceSection& section, std::size_t& outCount,
                                const LoadFailure& failure)
{
    const PrefabTemplate* prefab = ResolveTemplate(placement, ownerContext, ownerFile, ownerDoc, section, failure);
    if (!prefab)
        return false;
    if (!LibraryOf(placement).CanClone(*prefab))
        return FailForUnregisteredComponent(*prefab, failure);
    outCount = prefab->Plan.GetEntityCount();
    return true;
}

std::string PathUnderAssetRoot(const std::filesystem::path& file, const std::filesystem::path& assetRoot)
{
    std::string relative;
    return AssetPaths::TryMakeCanonicalRelativePath(assetRoot, file, relative) ? relative : PathToUtf8(file);
}

// Builds the template of the prefab file at `path` into the library of `placement`, a placement of
// that library's world. The builds of one placement read each prefab file once.
static const PrefabTemplate* BuildLibraryTemplate(PrefabPlacement& placement, const std::filesystem::path& path,
                                                  const GUID& source, std::string& error)
{
    SceneDoc ownerDoc;
    SceneDoc::Resource resource;
    resource.id = "prefab";
    resource.path = PathToUtf8(path);
    ownerDoc.resources.emplace(resource.id, resource);
    SceneDoc::PrefabInstanceSection section;
    section.id = PathToNativeUtf8(path.stem());
    section.sourceResourceId = resource.id;

    const SceneLoadOptions& options = placement.options;
    const SceneReadContext ownerCtx = MakeDocumentLoadContext(placement.world, path, ownerDoc, options);
    std::string message;
    std::filesystem::path file;
    int line = 0;
    const LoadFailure failure{&message, &file, &line};
    const PrefabTemplate* built = BuildTemplate(placement, ownerCtx, path, ownerDoc, section, path, source, failure);
    if (!built)
    {
        const std::filesystem::path assetRoot =
            options.Read.AssetRootOverride.empty() && options.Read.AssetResolver ? options.Read.AssetResolver->GetAssetRoot()
                                                                       : options.Read.AssetRootOverride;
        error = PathUnderAssetRoot(file.empty() ? path : file, assetRoot) + ":" + std::to_string(line) + ": " + message;
    }
    return built;
}

void LogRows(const PrefabTemplate& prefab, const PrefabTemplate* known)
{
    for (const PrefabTemplate::Row& row : prefab.Rows)
    {
        const SceneDegradation::Skip& skip = row.Skip;
        const auto isSame = [&skip](const PrefabTemplate::Row& other)
        { return other.Skip.entityId == skip.entityId && other.Skip.message == skip.message; };
        if (!known || std::ranges::none_of(known->Rows, isSame))
            Logger::Log::Warning("Prefab {}: entity \"{}\" at {}:{}: {}",
                                 PathToNativeUtf8(prefab.Path.filename()), skip.entityId,
                                 PathToNativeUtf8(skip.file.filename()), skip.line, skip.message);
    }
}

const PrefabTemplate* BuildTemplateFromFile(PrefabLibrary& library, const std::filesystem::path& path,
                                            const GUID& source, const SceneLoadOptions& options, std::string& error)
{
    PrefabPlacement placement{library.GetWorld(), options, nullptr};
    placement.usesLibrary = true;
    placement.library = &library;
    const PrefabTemplate* built = BuildLibraryTemplate(placement, path, source, error);
    if (built)
        LogRows(*built, nullptr);
    return built;
}

std::vector<std::string> BuildTemplatesFromFiles(PrefabLibrary& library, std::span<const PrefabFileToBuild> files,
                                                 const SceneLoadOptions& options)
{
    PrefabPlacement placement{library.GetWorld(), options, nullptr};
    placement.usesLibrary = true;
    placement.library = &library;
    std::vector<std::string> errors(files.size());
    for (std::size_t index = 0; index < files.size(); ++index)
        BuildLibraryTemplate(placement, files[index].Path, files[index].Source, errors[index]);
    return errors;
}

namespace
{
// A GUID that a PrefabRef field holds: the component type and the GUID's byte offset in it.
struct PrefabRefField
{
    ECS::ComponentTypeId TypeId = 0;
    std::uint32_t Offset = 0;
};
} // namespace

// Every PrefabRef GUID in the reflected fields of the component types that a scene saves.
static std::vector<PrefabRefField> CollectPrefabRefFields()
{
    std::vector<PrefabRefField> fields;
    for (const ECS::ComponentTypeId typeId : SceneSchemaRegistry::GetSavedComponentTypes())
    {
        for (const ECS::FieldInfo& field : ECS::ComponentFieldRegistry::Get(typeId))
        {
            if (field.Type != ECS::FieldTypeId::AssetGuid ||
                field.AssetCategory != static_cast<std::uint16_t>(AssetType::Prefab))
                continue;
            for (std::uint32_t offset = 0; offset + GUID::kSize <= field.Size; offset += GUID::kSize)
                fields.push_back({typeId, field.Offset + offset});
        }
    }
    return fields;
}

// Appends to `out` every non-null prefab GUID a PrefabRef field of `entities` in `world` holds.
static void CollectPrefabRefs(const ECS::World& world, std::span<const ECS::EntityHandle> entities,
                              std::span<const PrefabRefField> fields,
                              std::vector<GUID>& out)
{
    std::vector<std::uint8_t> bytes;
    for (const auto& [typeId, offset] : fields)
    {
        for (const ECS::EntityHandle entity : entities)
        {
            if (!world.HasComponent(entity, typeId) || !world.CaptureComponentBytes(entity, typeId, bytes) ||
                offset + GUID::kSize > bytes.size())
                continue;
            std::uint8_t raw[GUID::kSize];
            std::memcpy(raw, bytes.data() + offset, GUID::kSize);
            const GUID guid = GUID::FromBytes(raw);
            if (!guid.IsNull() && std::find(out.begin(), out.end(), guid) == out.end())
                out.push_back(guid);
        }
    }
}

FastHashSet<std::string, StringHash, std::equal_to<>> CollectSceneIdentities(ECS::World& world)
{
    FastHashSet<std::string, StringHash, std::equal_to<>> used;
    world.Query<ECS::Read<Components::SceneEntityTag>>().IncludeDisabled().Each(
        [&used](ECS::EntityHandle, const Components::SceneEntityTag& tag)
        {
            const std::string_view identity = tag.View();
            used.emplace(identity);
            if (const std::size_t dot = identity.find('.'); dot != std::string_view::npos)
                used.emplace(identity.substr(0, dot));
        });
    ReserveKeptIds(world, used);
    return used;
}

void TakeMissingAssetPaths(ECS::World& world, const ECS::World& source)
{
    const ECS::UnresolvedComponentStore* known = source.TryGetUnresolvedComponents();
    if (known && !known->ReferencePaths().empty())
        world.GetUnresolvedComponents().CopyReferences(*known);
}

// Returns the prefab `source` from the library, or builds it from its file. Null, with the cause in `error`, when it
// cannot be read.
static const PrefabTemplate* ResolveNamedPrefab(PrefabPlacement& placement, const GUID& source, std::string& error)
{
    if (const PrefabTemplate* resident = placement.library->FindByGuid(source))
        return resident;
    std::filesystem::path path;
    AssetType type = AssetType::Unknown;
    ISceneAssetResolver* resolver = placement.options.Read.AssetResolver;
    if (!resolver || !resolver->TryGetPathAndType(resolver->ResolveGuid(source), path, type))
    {
        error = "Scene: a PrefabRef names the asset " + source.ToString() +
                ", which the project does not have. Assign an existing prefab to the field.";
        return nullptr;
    }
    const PrefabTemplate* built = BuildLibraryTemplate(placement, path.lexically_normal(), source, error);
    if (built)
        LogRows(*built, nullptr);
    else
        error.insert(0, "Scene: a PrefabRef names a prefab that could not be loaded: ");
    return built;
}

// `fields` is empty when no caller has collected the PrefabRef fields. A project without such a field has an empty list.
static void HoldNamedPrefabs(PrefabLibrary& library, ECS::World& world, const SceneLoadOptions& options,
                             std::vector<GUID> named, std::optional<std::vector<PrefabRefField>> fields)
{
    // One placement builds every template of the hold, so a prefab nested in several of them is read once.
    PrefabPlacement placement{library.GetWorld(), options, nullptr};
    placement.usesLibrary = true;
    placement.library = &library;
    std::size_t next = 0;
    do
    {
        for (; next < named.size(); ++next)
        {
            const GUID source = named[next];
            std::string error;
            if (const PrefabTemplate* prefab = ResolveNamedPrefab(placement, source, error))
                library.Hold(world, *prefab);
            else
                library.WaitForPrefab(world, source, std::move(error));
        }
        // Each GUID enters `named` once and each prefab is followed once, so a cycle of prefabs ends.
        for (const PrefabTemplate* prefab : library.TakePrefabsToFollow(world))
        {
            if (!fields)
                fields = CollectPrefabRefFields();
            CollectPrefabRefs(library.GetWorld(), prefab->Entities, *fields, named);
        }
    } while (next < named.size());
}

void HoldNamedPrefabs(PrefabLibrary& library, ECS::World& world, const SceneLoadOptions& options,
                      std::vector<GUID> named)
{
    HoldNamedPrefabs(library, world, options, std::move(named), std::nullopt);
}

void HoldReferencedPrefabs(PrefabLibrary& library, ECS::World& world, const SceneLoadOptions& options,
                           std::span<const ECS::EntityHandle> entities)
{
    std::vector<PrefabRefField> fields = CollectPrefabRefFields();
    std::vector<GUID> named;
    CollectPrefabRefs(world, entities, fields, named);
    HoldNamedPrefabs(library, world, options, std::move(named), std::move(fields));
}

// Places the instance `section` at `instancePath` as a batch clone of its prefab's template, with
// scene identities from the addresses and the root marked with its source (and named after the
// instance when the prefab gives no name). Records the template's load-report rows again.
static bool PlaceInstanceFromLibrary(PrefabPlacement& placement, const SceneReadContext& ownerCtx,
                                     const std::filesystem::path& ownerFile, const SceneDoc& ownerDoc,
                                     const SceneDoc::PrefabInstanceSection& section, const std::string& instancePath,
                                     PlacedPrefab& out, const LoadFailure& failure)
{
    const PrefabTemplate* prefab = ResolveTemplate(placement, ownerCtx, ownerFile, ownerDoc, section, failure);
    if (!prefab)
        return false;

    ECS::World& world = placement.world;
    placement.library->Hold(world, *prefab);
    switch (placement.library->Clone(*prefab, world, placement.remap))
    {
    case ECS::CloneResult::Created:
        break;
    case ECS::CloneResult::NoRoom:
        return failure.Fail(ownerFile, section.headerLine,
                            "The prefab instance \"" + section.id + "\" is not placed: " +
                                world.DescribeEntityLimit());
    case ECS::CloneResult::NoMemory:
        // The clone checks room before allocation, so the world still has room and the sentence names memory.
        return failure.Fail(ownerFile, section.headerLine,
                            "The prefab instance \"" + section.id + "\" is not placed: " +
                                world.DescribeCreateRefusal());
    case ECS::CloneResult::StalePlan:
        return FailForUnregisteredComponent(*prefab, failure);
    }
    const std::span<const ECS::EntityHandle> targets = placement.remap.GetTargets();
    out.root = targets.front();
    out.members.clear();
    out.members.reserve(targets.size());
    for (std::size_t targetIndex = 0; targetIndex < targets.size(); ++targetIndex)
        out.members.emplace_back(prefab->Addresses[targetIndex], targets[targetIndex]);
    for (std::size_t targetIndex = 0; targetIndex < targets.size(); ++targetIndex)
    {
        const std::string path = JoinPath(instancePath, prefab->Addresses[targetIndex]);
        world.AddComponentImmediate(targets[targetIndex], Components::MakeSceneEntityTag(path));
    }
    if (prefab->RootTakesFallbackName)
        ApplyFallbackName(world, ownerCtx, out.root, LastIdOf(instancePath), instancePath);

    Components::PrefabInstance marker{};
    AssetReference source;
    if (TryResolveResourceIdToAssetReference(ownerCtx, section.sourceResourceId, source, nullptr))
        marker.Source = source.guid;
    world.AddComponentImmediate(out.root, marker);

    if (placement.degradation)
    {
        for (const PrefabTemplate::Row& row : prefab->Rows)
        {
            SceneDegradation::Skip skip = row.Skip;
            skip.entityId = JoinPath(instancePath, skip.entityId);
            skip.entityHandle = row.EntityIndex >= 0 ? targets[static_cast<std::size_t>(row.EntityIndex)]
                                                     : ECS::EntityHandle{};
            placement.degradation->skips.push_back(std::move(skip));
        }
    }
    return true;
}

// Places the prefab the section names at `instancePath` and marks its root with the source. The
// section's own override lines are the caller's to apply, against the caller's entity ids.
bool PlaceInstanceSection(PrefabPlacement& placement, const SceneReadContext& ownerCtx,
                          const std::filesystem::path& ownerFile, const SceneDoc& ownerDoc,
                          const SceneDoc::PrefabInstanceSection& section, const std::string& instancePath,
                          PlacedPrefab& out, const LoadFailure& failure)
{
    if (placement.usesLibrary)
        return PlaceInstanceFromLibrary(placement, ownerCtx, ownerFile, ownerDoc, section, instancePath, out, failure);
    return PlaceInstanceFromText(placement, ownerCtx, ownerFile, ownerDoc, section, instancePath, out, failure);
}

// The load-report row for an override line whose address names no entity of the instance: an
// orphaned override, or a line under a child that the section removes (`removedAddresses`). The load
// goes on; the line is not kept by a save.
static void RecordOrphanedOverride(SceneDegradation* degradation, const std::string& instancePath,
                                   std::string_view address, std::string component, std::string field,
                                   std::string_view line, const std::filesystem::path& ownerFile, int lineNo,
                                   ECS::EntityHandle root, std::span<const std::string> removedAddresses)
{
    if (!degradation)
        return;
    const bool underRemoved = std::ranges::any_of(
        removedAddresses, [address](const std::string& removed) { return IsAtOrUnder(address, removed); });
    const std::string quoted = "'" + std::string(line) + "' names \"" + std::string(address) + "\"";
    degradation->skips.push_back(SceneDegradation::Skip{
        JoinPath(instancePath, address), std::move(component), std::move(field),
        underRemoved ? quoted + ", a child that this instance removes. A save does not keep the line."
                     : quoted + ", which the prefab does not have. Delete the line, or put the entity back in the "
                                "prefab.",
        ownerFile, lineNo, /*preserved=*/false, root, /*componentType=*/0,
        underRemoved ? SceneDegradation::SkipKind::UnderRemovedEntity : SceneDegradation::SkipKind::OrphanedOverride,
        std::string(address)});
}

// True when the section changes a field of `component` at its address.
static bool HasFieldLinesFor(const SceneDoc::PrefabInstanceSection& section,
                             const SceneDoc::PrefabInstanceSection::AddressedComponent& component)
{
    for (const auto& fields : section.changedFields)
    {
        if (fields.address != component.address)
            continue;
        for (const auto& changed : fields.components)
        {
            if (changed.name == component.name)
                return true;
        }
    }
    return false;
}

// True when `section` adds or sets Markup at `address`.
static bool SectionAddsOrChangesMarkupAt(const SceneDoc::PrefabInstanceSection& section, std::string_view address)
{
    if (std::ranges::any_of(section.addedComponents, [address](const auto& component) {
            return component.address == address && IsMarkupComponent(component.name);
        }))
        return true;
    for (const auto& fields : section.changedFields)
    {
        if (fields.address != address)
            continue;
        if (std::ranges::any_of(fields.components, [](const SceneDoc::ComponentProps& comp) {
                return IsMarkupComponent(comp.name);
            }))
            return true;
    }
    return false;
}

// True when a game read skips a markup-owned Name or Spline override (-/+/field) at `address`,
// matching StripEditorOnlyComponents's file-local rule: only where `section` itself adds or sets
// Markup at `address`.
static bool GameReadSkipsMarkupOwnedOverride(const SceneDoc::PrefabInstanceSection& section,
                                             std::string_view address, std::string_view componentName)
{
    return !ReadsEditorOnlyComponents() && IsMarkupOwnedComponent(componentName) &&
           SectionAddsOrChangesMarkupAt(section, address);
}

// Destroys the member of `placed` at `address` and every member under it, removes them from
// `placed`, and appends their handles to `destroyed`.
static void RemoveMemberAndItsChildren(ECS::World& world, PlacedPrefab& placed, std::string_view address,
                                       std::vector<ECS::EntityHandle>& destroyed)
{
    const auto first =
        std::stable_partition(placed.members.begin(), placed.members.end(),
                              [address](const auto& member) { return !IsAtOrUnder(member.first, address); });
    for (auto it = first; it != placed.members.end(); ++it)
    {
        world.DestroyEntityImmediate(it->second);
        destroyed.push_back(it->second);
    }
    placed.members.erase(first, placed.members.end());
}

// True when `section` adds the component `name` at `address`.
static bool SectionAdds(const SceneDoc::PrefabInstanceSection& section, std::string_view address,
                        const std::string& name)
{
    return std::ranges::any_of(section.addedComponents, [address, &name](const auto& component)
                               { return component.address == address && component.name == name; });
}

// True when `section` adds the component of `schema` at `address`, under any of its names.
static bool SectionAddsComponentOf(const SceneDoc::PrefabInstanceSection& section, std::string_view address,
                                   const ISceneComponentSchema& schema)
{
    return std::ranges::any_of(section.addedComponents,
                               [address, &schema](const auto& component)
                               {
                                   if (component.address != address)
                                       return false;
                                   const ISceneComponentSchema* added = SceneSchemaRegistry::Find(component.name);
                                   return added && added->GetOwnedComponentType() == schema.GetOwnedComponentType();
                               });
}

// The schema of the component that a field line of `section` for `entity`, the member at `address`, changes. A line of
// a component that the section adds has the name of that line: a line with another name that can mean it is for what
// the prefab gives.
static const ISceneComponentSchema* FindOverriddenSchema(const ECS::World& world, ECS::EntityHandle entity,
                                                         const SceneDoc::PrefabInstanceSection& section,
                                                         std::string_view address, const std::string& name)
{
    const ISceneComponentSchema* named = SceneSchemaRegistry::Find(name);
    if (named || SectionAdds(section, address, name))
        return named;
    const ISceneComponentSchema* held = SceneSchemaRegistry::FindOnEntity(world, entity, name);
    return held && !SectionAddsComponentOf(section, address, *held) ? held : nullptr;
}

// One "-address/Component" line whose entity holds the component, with the schema that removes it.
struct ComponentRemoval
{
    const SceneDoc::PrefabInstanceSection::AddressedComponent* line = nullptr;
    ECS::EntityHandle entity;
    const ISceneComponentSchema* schema = nullptr;
};

// The component of the entity of `removal` that requires the component the line removes, or 0.
static ECS::ComponentTypeId RequirerOf(const ECS::World& world, const ComponentRemoval& removal)
{
    return world.FindRequirerOf(removal.entity, removal.schema->GetOwnedComponentType());
}

// True when a line of `waiting` already removes the component of `schema` from `entity`.
static bool IsWaiting(const std::vector<ComponentRemoval>& waiting, ECS::EntityHandle entity,
                      const ISceneComponentSchema* schema)
{
    return std::ranges::any_of(waiting, [entity, schema](const ComponentRemoval& removal) {
        return removal.entity == entity && removal.schema == schema;
    });
}

// Applies the "-address/Component" lines of `section`. A requirer that a later line removes leaves
// first, so the order of the lines does not matter. A line that names no entity, removes a component
// that the entity or the build does not have, or removes a component that another component of the
// entity requires or that cannot be removed is a load-report row.
static void RemoveOverriddenComponents(ECS::World& world, const std::filesystem::path& ownerFile,
                                       const SceneDoc::PrefabInstanceSection& section,
                                       const std::string& instancePath, const PlacedPrefab& placed,
                                       const std::vector<std::string>& removedHere, SceneDegradation* degradation)
{
    std::vector<ComponentRemoval> waiting;
    for (const auto& component : section.removedComponents)
    {
        const ECS::EntityHandle h = FindMember(placed, component.address);
        const std::string text = "-" + Addressed(component.address, component.authoredName);
        if (!h.IsValid())
        {
            RecordOrphanedOverride(degradation, instancePath, component.address, component.authoredName, {}, text,
                                   ownerFile, component.line, placed.root, removedHere);
            continue;
        }
        if (GameReadSkipsMarkupOwnedOverride(section, component.address, component.name))
            continue;
        const auto* schema = SceneSchemaRegistry::FindOnEntity(world, h, component.name);
        if (!schema)
        {
            const std::string unclear = SceneSchemaRegistry::DescribeUnclearName(component.name);
            // The prefab keeps its lines under the same name. Without them here, a save writes the removal again.
            if (!unclear.empty() && world.GetUnresolvedComponents().DiscardComponent(h, component.name))
                continue;
            if (degradation)
                degradation->skips.push_back(SceneDegradation::Skip{
                    JoinPath(instancePath, component.address), component.authoredName, {},
                    unclear.empty()
                        ? "'" + text + "' removes a component no loaded module registers. Delete the line, or load the "
                                       "module that registers " + component.authoredName + "."
                        : "'" + text + "' does not say which component it removes: " + unclear +
                              ". Write the full name in the file.",
                    ownerFile, component.line, /*preserved=*/false, h});
            continue;
        }
        // A game read added no editor-only component, so the line has nothing to remove.
        if (GameReadSkipsComponent(schema->GetOwnedComponentType()))
            continue;
        // A second line for a component that an earlier line removes finds the component gone.
        const bool isPresent = schema->IsPresent(world, h);
        if (!isPresent && DiscardKeptComponentsOf(world, h, schema->GetOwnedComponentType()))
            continue;
        if (!isPresent || IsWaiting(waiting, h, schema))
        {
            if (degradation)
                degradation->skips.push_back(SceneDegradation::Skip{
                    JoinPath(instancePath, component.address), component.authoredName, {},
                    "'" + text + "' removes a component the entity does not have. Delete the line.", ownerFile,
                    component.line, /*preserved=*/false, h});
            continue;
        }
        waiting.push_back(ComponentRemoval{&component, h, schema});
    }

    // Each pass removes every component that nothing on its entity requires, until a pass removes none.
    for (bool removedOne = true; removedOne && !waiting.empty();)
    {
        removedOne = false;
        for (auto it = waiting.begin(); it != waiting.end();)
        {
            if (RequirerOf(world, *it) != 0)
            {
                ++it;
                continue;
            }
            if (it->schema->Remove(world, it->entity))
                removedOne = true;
            else if (degradation)
                degradation->skips.push_back(SceneDegradation::Skip{
                    JoinPath(instancePath, it->line->address), it->line->authoredName, {},
                    "'-" + Addressed(it->line->address, it->line->authoredName) + "' names a component that no line "
                    "can remove. Delete the line.",
                    ownerFile, it->line->line, /*preserved=*/false, it->entity});
            it = waiting.erase(it);
        }
    }

    for (const ComponentRemoval& removal : waiting)
    {
        if (!degradation)
            continue;
        const auto& component = *removal.line;
        degradation->skips.push_back(SceneDegradation::Skip{
            JoinPath(instancePath, component.address), component.authoredName, {},
            "'-" + Addressed(component.address, component.authoredName) + "' removes " + component.authoredName +
                ", which " + std::string(SceneSchemaRegistry::ComponentNameForMessages(RequirerOf(world, removal))) +
                " of this entity requires. Delete the line.",
            ownerFile, component.line, /*preserved=*/false, removal.entity});
    }
}

// Applies the override lines of one [prefab] section to `placed`, whose root is at `instancePath`:
// removed entities, removed components, added components, then changed fields. A line that names no
// entity, or that removes a component the entity or the build does not have or another component of
// the entity requires, is a load-report row. `fromPrefab` has the parts that the section's prefab gives, and only
// these are removed. It is `placed`, except for a variant: `placed` then has the objects of the variant's file too.
static void ApplyInstanceOverrides(ECS::World& world, const SceneReadContext& ctx,
                                   const std::filesystem::path& ownerFile,
                                   const SceneDoc::PrefabInstanceSection& section, const std::string& instancePath,
                                   PlacedPrefab& placed, PlacedPrefab& fromPrefab, SceneDegradation* degradation)
{
    const std::size_t firstRow = degradation ? degradation->skips.size() : 0;

    // The addresses of the children that this section removes. A field that the prefab sets to one
    // of them names no entity.
    std::vector<std::string> removedHere;
    std::vector<ECS::EntityHandle> destroyed;
    for (const auto& removedEntity : section.removedEntities)
    {
        const bool isThere = FindMember(fromPrefab, removedEntity.address).IsValid();
        if (!isThere)
            RecordOrphanedOverride(degradation, instancePath, removedEntity.address, {}, {},
                                   "-entity " + removedEntity.address, ownerFile, removedEntity.line, placed.root,
                                   removedHere);
        // Without the part, the prefab can still have an object with an address under it. The line removes it too.
        RemoveMemberAndItsChildren(world, fromPrefab, removedEntity.address, destroyed);
        if (isThere)
            removedHere.push_back(removedEntity.address);
    }
    if (!destroyed.empty())
    {
        std::erase_if(placed.members, [&world](const auto& member)
                      { return !world.IsValid(member.second); });
        std::vector<ECS::EntityHandle> kept;
        kept.reserve(placed.members.size());
        for (const auto& [address, member] : placed.members)
            kept.push_back(member);
        world.ClearEntityReferences(kept, destroyed);
    }

    RemoveOverriddenComponents(world, ownerFile, section, instancePath, placed, removedHere, degradation);

    for (const auto& component : section.addedComponents)
    {
        const ECS::EntityHandle h = FindMember(placed, component.address);
        if (!h.IsValid())
        {
            RecordOrphanedOverride(degradation, instancePath, component.address, component.authoredName, {},
                                   "+" + Addressed(component.address, component.authoredName),
                                   ownerFile, component.line, placed.root, removedHere);
            continue;
        }
        // The component's field lines add it with their values below.
        if (HasFieldLinesFor(section, component))
            continue;
        if (GameReadSkipsMarkupOwnedOverride(section, component.address, component.name))
            continue;
        const SceneDoc::ComponentProps block{component.name, component.authoredName, {}};
        const std::string rowId = JoinPath(instancePath, component.address);
        if (const auto* schema = SceneSchemaRegistry::Find(component.name))
            ApplyComponentBlock(world, ctx, *schema, h, block, rowId, ownerFile, component.line, degradation);
        else
            PreserveOrDropUnhandledComponent(world, ctx, h, block, rowId, ownerFile);
    }

    for (const auto& fields : section.changedFields)
    {
        const ECS::EntityHandle h = FindMember(placed, fields.address);
        const std::string rowId = JoinPath(instancePath, fields.address);
        for (const auto& comp : fields.components)
        {
            const int line = comp.props.empty() ? section.headerLine : comp.props.front().second.line;
            if (!h.IsValid())
            {
                RecordOrphanedOverride(degradation, instancePath, fields.address, comp.originalName,
                                       comp.props.empty() ? std::string() : comp.props.front().first,
                                       Addressed(fields.address, comp.originalName + "." +
                                                                     (comp.props.empty() ? std::string()
                                                                                         : comp.props.front().first)),
                                       ownerFile, line, placed.root, removedHere);
                continue;
            }
            if (GameReadSkipsMarkupOwnedOverride(section, fields.address, comp.name))
                continue;
            const auto* schema = FindOverriddenSchema(world, h, section, fields.address, comp.name);
            if (!schema)
            {
                PreserveOrDropUnhandledComponent(world, ctx, h, comp, rowId, ownerFile);
                continue;
            }
            if (IsOlderBlock(fields.components, comp, *schema))
            {
                RecordOlderBlock(degradation, rowId, comp, *schema, ownerFile, line, h);
                continue;
            }
            // The line changes a component of the prefab, so it says which one a kept name there means.
            if (!SectionAdds(section, fields.address, comp.name))
                TakeKeptComponentsAs(world, h, *schema, ctx);
            ApplyComponentBlock(world, ctx, *schema, h, comp, rowId, ownerFile, line, degradation);
        }
    }

    RecordUnreadLines(section.unreadLines, instancePath, ownerFile, placed.root, firstRow, degradation);
}

// The address under a prefab's root of the entity `identity` names in the prefab's file: an entity
// id, an instance section's id, or an instance id, '.', and an address inside that instance. A part that the instance
// does not have has its address too, for what the file puts under it. ValidateDocument refused each other name, and a
// loop of parents.
static std::string AddressOfIdentity(const SceneDoc& doc, std::string_view identity,
                                     FlatMap<std::string, std::string>& addressByIdentity)
{
    const std::string key(identity);
    if (const std::string* known = addressByIdentity.Find(key))
        return *known;

    const std::optional<std::string>* parent = nullptr;
    std::string_view ownId;
    std::string_view rest;
    if (auto e = std::find_if(doc.entities.begin(), doc.entities.end(),
                              [identity](const auto& entity) { return entity.id == identity; });
        e != doc.entities.end())
    {
        parent = &e->parent;
        ownId = e->id;
    }
    else
    {
        const std::size_t dot = identity.find('.');
        const std::string_view sectionId = identity.substr(0, dot);
        auto b = std::find_if(doc.prefabInstances.begin(), doc.prefabInstances.end(),
                              [sectionId](const auto& instance) { return instance.id == sectionId; });
        if (b == doc.prefabInstances.end())
            return {};
        parent = &b->parent;
        ownId = b->id;
        if (dot != std::string_view::npos)
            rest = identity.substr(dot + 1);
    }

    std::string address;
    if (parent->has_value())
        address = JoinPath(AddressOfIdentity(doc, **parent, addressByIdentity), ownId);
    address = JoinPath(address, rest);
    addressByIdentity.InsertOrAssign(key, address);
    return address;
}

namespace
{
// A [prefab] section placed at `path`, whose override lines apply after every section of its file is placed. `address`
// is its place under the root of its prefab file; a scene has no root. With a `fault`, the prefab did not load, and
// `placed` is the root alone.
struct PlacedSection
{
    const SceneDoc::PrefabInstanceSection* section = nullptr;
    std::string path;
    std::string address;
    PlacedPrefab placed;
    const SceneIOError* fault = nullptr;
};
} // namespace

// Places the nested instances of `prefab` into `nested`, and adds the names that the file has for their parts to
// `entityByIdentity`. A part that its section removes has no name.
static bool PlaceNestedInstances(PrefabPlacement& placement, ParsedPrefab& prefab, const std::string& instancePath,
                                 std::vector<PlacedSection>& nested, EntityByFileName& entityByIdentity,
                                 FlatMap<std::string, std::string>& addressByIdentity, const LoadFailure& failure)
{
    const SceneDoc& doc = *prefab.doc;
    TemplateBuildLog* log = placement.buildLog;
    nested.reserve(doc.prefabInstances.size());
    for (const SceneDoc::PrefabInstanceSection& section : doc.prefabInstances)
    {
        std::string address = AddressOfIdentity(doc, section.id, addressByIdentity);
        nested.push_back({&section, JoinPath(instancePath, address), std::move(address), {}, nullptr});
        PlacedSection& instance = nested.back();
        const std::size_t firstOfSection = log ? log->origins.size() : 0;
        if (!PlaceInstanceSection(placement, prefab.ctx, prefab.path, doc, section, instance.path, instance.placed,
                                  failure))
            return false;
        for (std::size_t index = firstOfSection; log && index < log->origins.size(); ++index)
            log->origins[index].Ids = JoinPath(section.id, log->origins[index].Ids);
        for (const auto& [memberAddress, h] : instance.placed.members)
        {
            if (memberAddress.empty() || !RemovesPart(section, memberAddress))
                entityByIdentity[JoinPath(section.id, memberAddress)] = h;
        }
    }
    return true;
}

// Appends the roots of `instances`, which their file has a section for, and then their parts, which it has none for. The
// parts are the entities from outPartsBegin to outPartsEnd.
static void AppendInstances(const std::vector<PlacedSection>& instances, std::vector<ECS::EntityHandle>& entities,
                            std::size_t& outPartsBegin, std::size_t& outPartsEnd)
{
    const auto append = [&instances, &entities](bool isRoot)
    {
        for (const PlacedSection& instance : instances)
        {
            for (const auto& [address, member] : instance.placed.members)
            {
                if (address.empty() == isRoot)
                    entities.push_back(member);
            }
        }
        return entities.size();
    };
    outPartsBegin = append(/*isRoot=*/true);
    outPartsEnd = append(/*isRoot=*/false);
}

// Gives the parts of a prefab their places by its own file, as for a scene: first `ownEntities`, then its `nested`
// instances. The root gets none: its place in this file is no place among the siblings of an instance.
static void PlacePartsOfFile(ECS::World& world, const std::vector<ECS::EntityHandle>& ownEntities,
                             const std::vector<PlacedSection>& nested, ECS::EntityHandle prefabRoot)
{
    std::vector<ECS::EntityHandle> entities = ownEntities;
    LoadedEntities loaded;
    AppendInstances(nested, entities, loaded.PartsBegin, loaded.PartsEnd);
    loaded.All = entities;
    PlaceLoadedEntities(world, loaded, /*addedBehind=*/nullptr);
    world.RemoveComponentImmediate<Components::HierarchyOrder>(prefabRoot);
}

// Places `prefab` at `instancePath` into the placement's world, in layers, a later one winning per
// field: a variant's base; the prefab's own entities; its nested instances with their override
// lines; the variant's override lines. Every entity gets its scene identity from its path.
static bool PlacePrefab(PrefabPlacement& placement, ParsedPrefab& prefab, const std::string& instancePath,
                        PlacedPrefab& out, const LoadFailure& failure)
{
    ECS::World& world = placement.world;
    const SceneDoc& doc = *prefab.doc;

    // The file's own names for its entities: entity ids, instance ids, and "instance.address".
    EntityByFileName entityByIdentity;
    FlatMap<std::string, std::string> addressByIdentity;

    std::vector<PlacedSection> nested;
    if (!PlaceNestedInstances(placement, prefab, instancePath, nested, entityByIdentity, addressByIdentity, failure))
        return false;
    PlacedSection* variantRoot = nullptr;
    for (PlacedSection& instance : nested)
    {
        if (!instance.section->parent)
        {
            variantRoot = &instance;
            out.root = instance.placed.root;
        }
        for (const auto& [memberAddress, h] : instance.placed.members)
            out.members.emplace_back(JoinPath(instance.address, memberAddress), h);
    }

    std::vector<ECS::EntityHandle> created;
    created.reserve(doc.entities.size());
    std::vector<std::string> paths;
    paths.reserve(doc.entities.size());
    for (const auto& e : doc.entities)
    {
        std::string address = AddressOfIdentity(doc, e.id, addressByIdentity);
        const ECS::EntityHandle h = world.CreateEntity();
        if (!h.IsValid())
            return failure.Fail(prefab.path, e.headerLine,
                                "The entity \"" + e.id + "\" is not created: " + world.DescribeCreateRefusal());
        if (TemplateBuildLog* log = placement.buildLog)
        {
            const auto file = std::find(log->files.begin(), log->files.end(), prefab.path);
            log->entities.push_back(h);
            log->origins.push_back({static_cast<std::uint32_t>(file - log->files.begin()), e.headerLine, e.id});
        }
        std::string path = JoinPath(instancePath, address);
        if (placement.writesSceneTags)
            world.AddComponentImmediate(h, Components::MakeSceneEntityTag(path));
        if (address.empty())
            out.root = h;
        out.members.emplace_back(std::move(address), h);
        entityByIdentity[e.id] = h;
        created.push_back(h);
        paths.push_back(std::move(path));
    }
    std::stable_partition(out.members.begin(), out.members.end(),
                          [](const auto& member) { return member.first.empty(); });

    // The file's lines and its parents mean the file's own names.
    prefab.ctx.EntityIdMap = &entityByIdentity;
    prefab.ctx.EntityIdPrefix.clear();
    // Parent links, now that every entity of the file and of its nested instances exists.
    for (std::size_t entityIndex = 0; entityIndex < doc.entities.size(); ++entityIndex)
    {
        const SceneDoc::Entity& e = doc.entities[entityIndex];
        if (e.parent)
            LinkToParent(world, {created[entityIndex], e.id, *e.parent, e.headerLine, paths[entityIndex]}, prefab.ctx,
                         doc, prefab.path, placement.degradation);
    }
    for (const auto& instance : nested)
    {
        const SceneDoc::PrefabInstanceSection& section = *instance.section;
        if (section.parent)
            LinkToParent(world, {instance.placed.root, section.id, *section.parent, section.headerLine, instance.path},
                         prefab.ctx, doc, prefab.path, placement.degradation);
    }

    for (std::size_t entityIndex = 0; entityIndex < doc.entities.size(); ++entityIndex)
    {
        const SceneDoc::Entity& e = doc.entities[entityIndex];
        // A member's fallback name is its id; the root's is the instance's own id.
        const std::string_view fallbackName = e.parent ? std::string_view(e.id) : LastIdOf(instancePath);
        ApplyEntityComponents(world, prefab.ctx, prefab.path, created[entityIndex], e, paths[entityIndex], fallbackName,
                              placement.degradation);
    }

    for (auto& instance : nested)
    {
        if (&instance != variantRoot)
            ApplyInstanceOverrides(world, prefab.ctx, prefab.path, *instance.section, instance.path, instance.placed,
                                   instance.placed, placement.degradation);
    }
    if (variantRoot)
        ApplyInstanceOverrides(world, prefab.ctx, prefab.path, *variantRoot->section, instancePath, out,
                               variantRoot->placed, placement.degradation);
    prefab.ctx.EntityIdMap = nullptr;

    std::erase_if(out.members, [&world](const auto& member) { return !world.IsValid(member.second); });
    PlacePartsOfFile(world, created, nested, out.root);
    return true;
}

// Records each field line of `section` on the member of `placed` it addresses, so the field stays an
// override when its value equals the prefab's. The root's placement is no override.
static void RecordSectionFields(const ECS::World& world, const SceneDoc::PrefabInstanceSection& section,
                                const PlacedPrefab& placed)
{
    PrefabOverrideRecords& records = PrefabOverrideRecords::Get();
    for (const auto& fields : section.changedFields)
    {
        const ECS::EntityHandle member = FindMember(placed, fields.address);
        if (!member.IsValid())
            continue;
        for (const auto& component : fields.components)
        {
            if (fields.address.empty() && IsPlacementComponent(component.name))
                continue;
            for (const auto& property : component.props)
                records.Record(world, member, component.name, property.first);
        }
    }
}

// Why the prefab of `section` is not there for a load. Null when its template is in the library.
static const SceneIOError* FindPrefabFault(const PrefabPlacement& placement, const SceneDoc& doc,
                                           const SceneDoc::PrefabInstanceSection& section)
{
    if (section.readError)
        return &*section.readError;
    const std::filesystem::path& path = *doc.resolvedResourcePaths.Find(section.sourceResourceId);
    return placement.unbuiltPrefabs.Empty() ? nullptr
                                            : placement.unbuiltPrefabs.Find(PathToUtf8(path.lexically_normal()));
}

// Creates the root of `instance`, whose prefab did not load.
static bool PlaceRootAlone(PrefabPlacement& placement, const std::filesystem::path& sceneFilePath, const SceneDoc& doc,
                           PlacedSection& instance, const LoadFailure& failure)
{
    ECS::World& world = placement.world;
    const ECS::EntityHandle root = world.CreateEntity();
    if (!root.IsValid())
        return failure.Fail(sceneFilePath, instance.section->headerLine,
                            "The prefab instance \"" + instance.section->id + "\" is not placed: " +
                                world.DescribeCreateRefusal());
    world.AddComponentImmediate(root, Components::MakeSceneEntityTag(instance.path));
    world.AddComponentImmediate(root, MakeSceneLostPrefab(doc.resources.at(instance.section->sourceResourceId),
                                                          *instance.fault, placement.options.Read.ProjectRoot));
    instance.placed.root = root;
    instance.placed.members.emplace_back(std::string(), root);
    return true;
}

// Places the [prefab] sections of `doc` into `instances`. A stop leaves there each instance with entities in the world.
static bool PlaceSections(PrefabPlacement& placement, SceneReadContext& sceneCtx,
                          const std::filesystem::path& sceneFilePath, const SceneDoc& doc, const std::string& idPrefix,
                          std::vector<PlacedSection>& instances, Instantiated& out, const LoadFailure& failure)
{
    ECS::World& world = placement.world;
    sceneCtx.EntityIdMap = &out.idToEntity;
    sceneCtx.EntityIdPrefix = idPrefix;

    instances.reserve(doc.prefabInstances.size());
    for (const auto& section : doc.prefabInstances)
    {
        instances.push_back({&section, idPrefix + section.id, {}, {}, FindPrefabFault(placement, doc, section)});
        PlacedSection& instance = instances.back();
        const bool placed = instance.fault
                                ? PlaceRootAlone(placement, sceneFilePath, doc, instance, failure)
                                : PlaceInstanceSection(placement, sceneCtx, sceneFilePath, doc, section, instance.path,
                                                       instance.placed, failure);
        if (!placed)
            return false;
        for (const auto& [address, h] : instance.placed.members)
            out.idToEntity[JoinPath(instance.path, address)] = h;
    }

    // An override line can name a member of any instance of the scene, so every instance is placed
    // before a line applies. A member that a "-entity" line removes names no entity for any line.
    for (const PlacedSection& instance : instances)
    {
        for (const auto& removedEntity : instance.section->removedEntities)
        {
            for (const auto& [address, h] : instance.placed.members)
            {
                if (IsAtOrUnder(address, removedEntity.address))
                    out.idToEntity.erase(JoinPath(instance.path, address));
            }
        }
    }

    for (PlacedSection& instance : instances)
    {
        if (instance.fault)
        {
            KeepLostPrefabLines(world, sceneCtx, instance.placed.root, instance.path, *instance.section, sceneFilePath,
                                placement.degradation);
            ReportLostFile("the instance has no parts, because its prefab did not load: ", *instance.fault,
                           instance.path, instance.placed.root, sceneFilePath, instance.section->headerLine,
                           placement.options.Read.ProjectRoot, placement.degradation);
            continue;
        }
        ApplyInstanceOverrides(world, sceneCtx, sceneFilePath, *instance.section, instance.path, instance.placed,
                               instance.placed, placement.degradation);
        RecordSectionFields(world, *instance.section, instance.placed);
    }

    for (const PlacedSection& instance : instances)
    {
        const SceneDoc::PrefabInstanceSection& section = *instance.section;
        if (section.parent)
            LinkToParent(world, {instance.placed.root, section.id, *section.parent, section.headerLine, instance.path},
                         sceneCtx, doc, sceneFilePath, placement.degradation);
    }
    return true;
}

// Places every [prefab] section of a scene (or of a prefab file loaded on its own) under the ids
// the scene's own lines use, applies each section's override lines, and links each instance root to
// its parent (LinkToParent). The scene's own entities exist when it runs; their lines apply when it returns.
bool PlaceSceneInstances(PrefabPlacement& placement, SceneReadContext& sceneCtx,
                         const std::filesystem::path& sceneFilePath, const SceneDoc& doc,
                         const std::string& idPrefix, Instantiated& out, const LoadFailure& failure)
{
    std::vector<PlacedSection> instances;
    const bool placed = PlaceSections(placement, sceneCtx, sceneFilePath, doc, idPrefix, instances, out, failure);
    // Also after a stop: a load that fails beside other scenes removes what it created.
    AppendInstances(instances, out.created, out.partsBegin, out.partsEnd);
    return placed;
}

} // namespace GameEngine::Scene
