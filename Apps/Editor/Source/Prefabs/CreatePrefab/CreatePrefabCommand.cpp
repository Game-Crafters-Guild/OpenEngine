#include "Prefabs/CreatePrefab/CreatePrefabCommand.h"

#include "EditorChangeNotifications.h"
#include "SceneView/SceneViewNoticeOverlay.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/Name.h"
#include "Components/PrefabInstance.h"
#include "Components/SceneEntityTag.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "Logger/Logger.h"
#include "Scene/PrefabAuthoring.h"
#include "Types/PathUtils.h"
#include "Types/Types.h"
#include "UndoRedo/History/HistoryFileStep.h"

#include <algorithm>
#include <format>
#include <string_view>
#include <system_error>
#include <utility>

namespace GameEngine::Editor
{

namespace
{

// The number of instances of `prefab` in `world`.
std::size_t CountInstancesOf(ECS::World& world, const GUID& prefab)
{
    std::size_t count = 0;
    world.Query<ECS::Read<Components::PrefabInstance>>().IncludeDisabled().Each(
        [&count, &prefab](ECS::EntityHandle, const Components::PrefabInstance& instance)
        { count += instance.Source == prefab ? 1u : 0u; });
    return count;
}

// A scene file written at or after `since` that names `prefab`, or nothing. Only the scenes written
// since then are read.
std::optional<std::filesystem::path> FindSceneWrittenSinceThatUses(const GUID& prefab,
                                                                   std::filesystem::file_time_type since)
{
    AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    for (const GUID& scene : registry.GetAssetsByType(AssetType::Scene))
    {
        AssetMetadata metadata;
        if (!registry.TryGetAssetMetadata(scene, metadata))
            continue;
        std::error_code ec;
        const std::filesystem::file_time_type written = std::filesystem::last_write_time(metadata.Path, ec);
        if (ec || written < since)
            continue;
        const auto uses = registry.RefreshDependencies(scene);
        if (std::find(uses.begin(), uses.end(), prefab) != uses.end())
            return metadata.Path;
    }
    return std::nullopt;
}

// True when the asset `prefab` has a file, at the path of its create or where the user moved it.
bool HasFile(const GUID& prefab)
{
    AssetMetadata metadata;
    if (!EngineCore::GetInstance().GetAssetManager().GetRegistry().TryGetAssetMetadata(prefab, metadata))
        return false;
    std::filesystem::path extended;
    std::error_code ec;
    return std::filesystem::exists(FileSystem::SystemPathOf(metadata.Path, extended), ec);
}

std::string StepNameOf(ECS::World& world, ECS::EntityHandle root)
{
    const auto* name = world.GetComponent<Components::Name>(root);
    return name && !name->View().empty() ? std::format("Create Prefab {}", name->View()) : "Create Prefab";
}

// The scene identity and the instance marker that each entity of `members` has now.
std::vector<Scene::PrefabIdentityBefore> CaptureIdentities(ECS::World& world,
                                                           const std::vector<Scene::PrefabIdentityBefore>& members)
{
    std::vector<Scene::PrefabIdentityBefore> identities;
    identities.reserve(members.size());
    for (const Scene::PrefabIdentityBefore& member : members)
    {
        Scene::PrefabIdentityBefore& identity = identities.emplace_back();
        identity.Entity = member.Entity;
        if (const auto* tag = world.GetComponent<Components::SceneEntityTag>(member.Entity))
            identity.Tag = *tag;
        if (const auto* marker = world.GetComponent<Components::PrefabInstance>(member.Entity))
            identity.Marker = *marker;
    }
    return identities;
}

// Takes the scene id out of each member that another entity has now: a scene save gave it to that entity while the
// member did not have it. The next save gives the member a new one.
void DropIdsOfOtherEntities(ECS::World& world, std::vector<Scene::PrefabIdentityBefore>& members)
{
    FastHashMap<std::string_view, Scene::PrefabIdentityBefore*> memberOf;
    for (Scene::PrefabIdentityBefore& member : members)
        if (member.Tag && !member.Tag->View().empty())
            memberOf.emplace(member.Tag->View(), &member);
    std::vector<Scene::PrefabIdentityBefore*> taken;
    world.Query<ECS::Read<Components::SceneEntityTag>>().IncludeDisabled().Each(
        [&memberOf, &taken](ECS::EntityHandle entity, const Components::SceneEntityTag& tag)
        {
            const auto member = memberOf.find(tag.View());
            if (member != memberOf.end() && member->second->Entity != entity)
                taken.push_back(member->second);
        });
    for (Scene::PrefabIdentityBefore* member : taken)
        member->Tag.reset();
}

} // namespace

std::string CreatePrefabCommand::DescribeReplaceRefusal(ECS::World& world, const std::filesystem::path& prefabFile)
{
    // A Replace changes every instance of the old prefab at the next save, so it waits for Apply.
    const GUID replaced = EngineCore::GetInstance().GetAssetManager().ResolveAssetGuid(prefabFile);
    const std::size_t instances = replaced.IsNull() ? 0 : CountInstancesOf(world, replaced);
    if (instances == 0)
        return {};
    return std::format("{} cannot be replaced while {} {} in this scene {} it. Choose another name.",
                       PathToNativeUtf8(prefabFile.filename()), instances, instances == 1 ? "instance" : "instances",
                       instances == 1 ? "uses" : "use");
}

CreatePrefabCommand::CreatePrefabCommand(ConstructionKey, ECS::World& world, EditorChangeNotifications* notifications,
                                         ECS::EntityHandle root, const std::filesystem::path& prefabFile)
    : m_Name(StepNameOf(world, root))
    , m_World(world)
    , m_Notifications(notifications)
    , m_PrefabFile(prefabFile, &EngineCore::GetInstance().GetAssetManager())
{
}

std::unique_ptr<CreatePrefabCommand> CreatePrefabCommand::Create(ECS::World& world,
                                                                 EditorChangeNotifications* notifications,
                                                                 ECS::EntityHandle root,
                                                                 const std::filesystem::path& prefabFile, bool replace,
                                                                 std::string& outError)
{
    if (!world.IsValid(root))
    {
        outError = "Cannot create a prefab: the entity no longer exists. Select an entity in the scene.";
        return nullptr;
    }
    auto command = std::make_unique<CreatePrefabCommand>(ConstructionKey{}, world, notifications, root, prefabFile);
    std::filesystem::path extended;
    const std::filesystem::path& systemFile = FileSystem::SystemPathOf(prefabFile, extended);
    std::error_code ec;
    if (replace && FileSystem::IsNameTaken(prefabFile))
    {
        if (std::string refusal = DescribeReplaceRefusal(world, prefabFile); !refusal.empty())
        {
            outError = std::move(refusal);
            return nullptr;
        }
    }
    Scene::CreatedPrefab created =
        Scene::CreatePrefab(world, root, prefabFile, outError,
                            replace ? Scene::ExistingPrefabFile::Replace : Scene::ExistingPrefabFile::Refuse);
    if (created.Prefab.IsNull())
        return nullptr;
    command->m_Prefab = created.Prefab;
    command->m_MembersBefore = std::move(created.Members);
    // A root without a scene id keeps the one of the create after an undo. So a scene save gives it to no other entity,
    // and the redo brings back the instance that the scene file names.
    if (auto& rootTag = command->m_MembersBefore.front().Tag; !rootTag || rootTag->View().empty())
        rootTag = *world.GetComponent<Components::SceneEntityTag>(root);
    command->m_ReplacedText = std::move(created.ReplacedText);
    if (!command->m_ReplacedText)
        command->m_File.emplace(command->m_Name, prefabFile, &EngineCore::GetInstance().GetAssetManager());
    else if (std::string text; ReadFileTextShared(prefabFile, text))
        command->m_WrittenText = std::move(text);
    command->m_WrittenAt = std::filesystem::last_write_time(systemFile, ec);
    return command;
}

ReplayResult CreatePrefabCommand::ExchangeText(std::string_view replay, const std::string& text,
                                               std::optional<std::string>& kept)
{
    m_SkipReason.clear();
    std::optional<std::string> current; // the exchange keeps it
    const FileReplay replayOfText{.File = m_PrefabFile, .Step = this, .Expected = kept, .Shown = text};
    if (const std::optional<ReplayResult> stop = FindWhatStopsAFileReplay(replayOfText, current, m_SkipReason))
        return *stop;
    const std::filesystem::path file = m_PrefabFile.Get();
    std::string reason;
    if (FileSystem::ExchangeFileText(file, text, kept, reason))
    {
        m_PrefabFile.MarkFileRestored();
        return ReplayResult::Written;
    }
    const std::string fix =
        std::format("Make sure that you can read and write the file and its folder and that the disk has free space, "
                    "then {} again before you close the scene: only the undo history has the prefab that goes there.",
                    replay);
    Logger::Log::Error("Prefabs: the {} of {} cannot write {}: {}. {}", replay, m_Name, PathToNativeUtf8(file), reason,
                       fix);
    ShowSceneViewNoticeOrDialog(std::format("Create not {}ne", replay),
                                std::format("The {} cannot write \"{}\" ({}). {}", replay,
                                            PathToUtf8(file.filename()), reason, fix));
    return ReplayResult::Refused;
}

bool CreatePrefabCommand::UndoFile()
{
    if (m_ReplacedText)
        return ExchangeText("undo", *m_ReplacedText, m_WrittenText) != ReplayResult::Refused;
    if (const std::optional<std::filesystem::path> scene = FindSceneWrittenSinceThatUses(m_Prefab, m_WrittenAt))
    {
        const std::filesystem::path file = m_PrefabFile.Get();
        Logger::Log::Info("Prefabs: the undo of {} keeps {}, because the saved scene {} uses it.", m_Name,
                          PathToNativeUtf8(file), PathToNativeUtf8(*scene));
        ShowSceneViewNotice(std::format("{} stays in the project, because the saved scene {} uses it.",
                                        PathToNativeUtf8(file.filename()), PathToNativeUtf8(scene->filename())));
        return true;
    }
    return m_File->TryUndo() != ReplayResult::Refused;
}

ReplayResult CreatePrefabCommand::RedoFile()
{
    if (m_ReplacedText)
        return m_WrittenText ? ExchangeText("redo", *m_WrittenText, m_ReplacedText) : ReplayResult::PassedOver;
    const ReplayResult result = m_File->TryRedo();
    // The undo deleted no file: a scene uses it, it was gone, or another file had its name.
    return result == ReplayResult::PassedOver && HasFile(m_Prefab) ? ReplayResult::Written : result;
}

ReplayResult CreatePrefabCommand::TryUndo()
{
    // The file first, because the system can refuse it. Each step after it can run again after a std::bad_alloc.
    if (!m_IsFileUndone)
    {
        std::vector<Scene::PrefabIdentityBefore> members = CaptureIdentities(m_World, m_MembersBefore);
        if (!UndoFile())
            return ReplayResult::Refused;
        m_MembersDone = std::move(members);
        m_IsFileUndone = true;
    }
    DropIdsOfOtherEntities(m_World, m_MembersBefore);
    Scene::RestorePrefabIdentities(m_World, m_MembersBefore);
    if (m_ReplacedText)
        Scene::RebuildPrefab(m_Prefab);
    NotifyWorldStructure(m_Notifications, &m_World);
    return ReplayResult::Written;
}

ReplayResult CreatePrefabCommand::TryRedo()
{
    if (m_IsFileUndone)
    {
        // A scene save can have given the entities other ids since the undo. The next undo gives those back.
        std::vector<Scene::PrefabIdentityBefore> members = CaptureIdentities(m_World, m_MembersBefore);
        if (const ReplayResult result = RedoFile(); result != ReplayResult::Written)
            return result;
        m_MembersBefore = std::move(members);
        m_IsFileUndone = false;
    }
    // Before the entities are an instance again, because a rebuild changes the instances of the prefab, and these must
    // stay as the user sees them.
    Scene::RebuildPrefab(m_Prefab);
    Scene::RestorePrefabIdentities(m_World, m_MembersDone);
    NotifyWorldStructure(m_Notifications, &m_World);
    return ReplayResult::Written;
}

} // namespace GameEngine::Editor
