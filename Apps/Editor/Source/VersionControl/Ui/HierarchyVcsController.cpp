#include "VersionControl/Ui/HierarchyVcsController.h"

#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/SceneEntityTag.h"
#include "ECS/ECSTemplates.h"
#include "EditorContext.h"
#include "Editor/Hierarchy/HierarchyEntity/HierarchyEntityDecode.h"
#include "Editor/Vcs/VcsStatusUi.h"
#include "EditorChangeNotifications.h"
#include "EditorContextMenu/UIContextMenu.h"
#include "Logger/Logger.h"
#include "Panels/HierarchyPanel.h"
#include "PlayMode/PlayModeManager.h"
#include "Scene/WorldSnapshotCommand.h"
#include "Types/StringHash.h"
#include "UI/EditorIcons.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UndoRedo/EntityComponentsEdit.h"
#include "UndoRedo/UndoRedoService.h"
#include "VersionControl/EditorVersionControlService.h"
#include "VersionControl/SceneDiff/SceneBaselineRevert.h"
#include "VersionControl/SceneDiff/SceneDiffLiveOverlay.h"

#include <functional>
#include <algorithm>
#include <sstream>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
constexpr uint32_t kCmdLockEntity = 0x41B0;
constexpr uint32_t kCmdLockSceneAcquire = 0x41B1;
constexpr uint32_t kCmdLockSceneRelease = 0x41B2;
constexpr uint32_t kCmdLockSceneRequest = 0x41B3;
constexpr uint32_t kCmdLockSceneRefresh = 0x41B4;
constexpr uint32_t kCmdRevertEntityToBaseline = 0x41B5;
constexpr uint32_t kCmdRestoreGhostEntity = 0x41B6;

// Descendant-only markers are deliberately neutral: the row itself is
// unchanged, so it must not borrow an Added/Modified/Removed colour.
constexpr uint32_t kDescendantOnlyDotColor = 0xFF9AA0A6u;

// The entities that one frame reads to find the rows of removed entities: 163,000 entities take 80 frames.
constexpr size_t kGhostScanEntitiesPerFrame = 2048;

const char* DiffClass(SceneDiffState state)
{
    switch (state)
    {
        case SceneDiffState::Added: return "hierarchy-vcs-diff-added";
        case SceneDiffState::Removed: return "hierarchy-vcs-diff-removed";
        case SceneDiffState::Modified: return "hierarchy-vcs-diff-modified";
        case SceneDiffState::Unchanged: return nullptr;
    }
    return nullptr;
}

std::string DiffTooltip(std::string_view providerName,
                        const SceneObjectDiff& object,
                        const SceneChangeCounts* descendantCounts)
{
    std::ostringstream tooltip;
    if (!providerName.empty())
        tooltip << providerName << " · ";
    tooltip << SceneDiffStateLabel(object.State);
    const std::string& label = object.CurrentLabel.empty() ? object.OriginalLabel : object.CurrentLabel;
    if (!label.empty())
        tooltip << "\nEntity: " << label;
    if (object.WasReparented())
        tooltip << "\nReparented · "
                << (object.OriginalParent.empty() ? "root" : object.OriginalParent)
                << " -> "
                << (object.CurrentParent.empty() ? "root" : object.CurrentParent);
    for (const ScenePropertyDiff& property : object.Properties)
    {
        if (property.State == SceneDiffState::Unchanged)
            continue;
        tooltip << '\n' << SceneDiffStateLabel(property.State) << " · " << property.Key;
        if (!property.OriginalValue.empty())
            tooltip << "\n  Baseline: " << property.OriginalValue;
        if (!property.CurrentValue.empty())
            tooltip << "\n  Current: " << property.CurrentValue;
    }
    if (descendantCounts)
    {
        const uint32_t total =
            (*descendantCounts)[0] + (*descendantCounts)[1] + (*descendantCounts)[2];
        if (total > 0)
            tooltip << "\nDescendants: " << total << " changed"
                    << "\n  Added: " << (*descendantCounts)[0]
                    << " · Modified: " << (*descendantCounts)[1]
                    << " · Removed: " << (*descendantCounts)[2];
    }
    return tooltip.str();
}

std::string DescendantTooltip(std::string_view providerName,
                              std::string_view entityLabel,
                              const SceneChangeCounts& counts)
{
    std::ostringstream tooltip;
    if (!providerName.empty())
        tooltip << providerName << " · ";
    tooltip << "Changed descendants";
    if (!entityLabel.empty())
        tooltip << "\nEntity: " << entityLabel;
    tooltip << "\nDescendants: " << counts[0] + counts[1] + counts[2] << " changed"
            << "\n  Added: " << counts[0]
            << " · Modified: " << counts[1]
            << " · Removed: " << counts[2];
    return tooltip.str();
}

ECS::EntityHandle EffectiveParent(ECS::World& world, ECS::EntityHandle entity)
{
    if (!entity.IsValid() || !world.IsValid(entity))
        return {};
    if (auto* parent = world.GetComponent<Components::Parent>(entity);
        parent && parent->Entity.IsValid() && world.IsValid(parent->Entity))
        return parent->Entity;
    return {};
}
} // namespace

HierarchyVcsController::HierarchyVcsController(HierarchyPanel& panel)
    : m_Panel(panel)
{
}

HierarchyVcsController::~HierarchyVcsController()
{
    DetachService();
}

void HierarchyVcsController::DetachService()
{
    // Cancel keeps a refresh that is already queued from running.
    m_AnswersRefresh.Cancel();
    m_AnswersSubscription.Reset();
}

void HierarchyVcsController::SetContext(const EditorContext* context)
{
    DetachService();
    SceneVersionControl* scene = EditorVersionControlService::SceneOf(context);
    if (!scene)
        return;
    m_AnswersRefresh = UI::UiCoalescedPost(m_Panel.GetPostHandle(), [this]() { ShowNewAnswers(); });
    m_AnswersSubscription = scene->AddListener([refresh = m_AnswersRefresh]() { refresh.Request(); });
}

void HierarchyVcsController::ShowNewAnswers()
{
    // The answer about one entity that the Inspector or the lock menu asked for changes no row.
    const SceneVersionControl* scene = SceneState();
    if (scene && std::exchange(m_ShownSceneRevision, scene->SceneRevision()) != scene->SceneRevision())
        Refresh();
    OpenAwaitedLockMenu();
}

SceneVersionControl* HierarchyVcsController::SceneState() const
{
    return EditorVersionControlService::SceneOf(m_Panel.m_Context);
}

const SceneObjectDiff* HierarchyVcsController::FindChange(std::string_view stableKey) const
{
    const SceneVersionControl* scene = SceneState();
    const SceneChanges* changes = scene ? scene->Changes() : nullptr;
    if (!changes)
        return nullptr;
    const auto found = changes->Entities.find(stableKey);
    return found == changes->Entities.end() ? nullptr : &found->second;
}

std::string_view HierarchyVcsController::ProviderName() const
{
    const SceneVersionControl* scene = SceneState();
    return scene ? std::string_view(scene->ProviderName()) : std::string_view{};
}

void HierarchyVcsController::SetIndicatorVisibilityToggle(std::function<void()> toggle)
{
    m_IndicatorVisibilityToggle = std::move(toggle);
}

void HierarchyVcsController::ToggleIndicatorVisibility()
{
    if (m_IndicatorVisibilityToggle)
        m_IndicatorVisibilityToggle();
}

void HierarchyVcsController::Refresh()
{
    if (!IsEditMode())
        return;
    CountUnsavedDescendants();
    FindGhostRows();
    RefreshLiveState();
}

void HierarchyVcsController::RefreshLiveState()
{
    // Not only a refresh of the tree: that one binds just the rows that changed in the world when there are any.
    m_Panel.RePresentHeldRows();
}

bool HierarchyVcsController::IsEditMode() const
{
    return !m_Panel.m_Context || !m_Panel.m_Context->PlayMode ||
           m_Panel.m_Context->PlayMode->GetState() == PlayModeState::Edit;
}

bool HierarchyVcsController::IsSceneLocked() const
{
    // Holding the lock is what grants the right to edit, so only someone else's
    // lock presents the hierarchy as locked.
    const SceneVersionControl* scene = SceneState();
    return scene && scene->Lock().State == VCSLockState::LockedByOthers;
}

std::string HierarchyVcsController::LockTooltip(bool locallyLocked) const
{
    std::string text = locallyLocked ? "Editor lock: entity is locked"
                                     : "Editor lock: entity is unlocked";
    const SceneVersionControl* scene = SceneState();
    const VCSLockInfo lock = scene ? scene->Lock() : VCSLockInfo{};
    if (lock.State == VCSLockState::LockedByMe)
        text += "\n" + scene->ProviderName() + ": scene file locked by you";
    else if (lock.State == VCSLockState::LockedByOthers)
        text += "\n" + scene->ProviderName() + ": scene file locked by " +
                (lock.Owner.empty() ? std::string("another user") : lock.Owner);
    text += "\nRight-click for lock actions";
    return text;
}

void HierarchyVcsController::DecorateRow(ECS::EntityHandle entity, UIElement& row)
{
    for (const auto& child : row.GetChildren())
        if (child && child->HasClass("tree-row-lock"))
        {
            const bool locallyLocked =
                m_Panel.m_LockedEntities.count(entity) != 0;
            child->SetTooltip(LockTooltip(locallyLocked));
            break;
        }

    UIElement* diffDot = nullptr;
    for (const auto& child : row.GetChildren())
        if (child && child->HasClass("hierarchy-vcs-diff-dot"))
        {
            diffDot = child.get();
            break;
        }

    if (!AreVcsSceneDiffIndicatorsVisible())
    {
        row.RemoveClass("has-vcs-diff");
        if (diffDot)
        {
            diffDot->Style().Set(Style::Display, DisplayMode::None);
            diffDot->SetTooltip("");
        }
        return;
    }

    const SceneObjectDiff* diff = FindEntityDiff(entity);
    const bool liveAdded = IsLiveAddedEntity(entity);
    // Removed cannot describe a row that exists: it means the entity is gone
    // from the file but alive in the world (an unsaved restore), which the
    // ghost suppression already accounts for.
    const bool hasDiff = liveAdded || (diff && diff->State != SceneDiffState::Removed);
    const SceneChangeCounts descendants = DescendantCounts(entity);
    const bool hasDescendantDiff = descendants != SceneChangeCounts{};

    if ((hasDiff || hasDescendantDiff) && !diffDot)
    {
        auto dot = std::make_unique<UIElement>();
        dot->AddClass("hierarchy-vcs-diff-dot");
        diffDot = dot.get();
        row.AddChild(std::move(dot));
    }
    if (!diffDot)
    {
        row.RemoveClass("has-vcs-diff");
        return;
    }

    diffDot->RemoveClass("hierarchy-vcs-diff-added");
    diffDot->RemoveClass("hierarchy-vcs-diff-removed");
    diffDot->RemoveClass("hierarchy-vcs-diff-modified");
    diffDot->RemoveClass("hierarchy-vcs-diff-descendant");
    if (!hasDiff && !hasDescendantDiff)
    {
        row.RemoveClass("has-vcs-diff");
        diffDot->Style().Set(Style::Display, DisplayMode::None);
        diffDot->SetTooltip("");
        return;
    }

    // Only a row that really shows the dot reserves its strip; reserving it on
    // every row cuts names short for a marker that is not there.
    row.AddClass("has-vcs-diff");

    const SceneDiffState state =
        liveAdded ? SceneDiffState::Added
                  : (hasDiff ? diff->State : SceneDiffState::Modified);
    if (const char* cssClass = DiffClass(state))
        diffDot->AddClass(cssClass);
    if (!hasDiff)
        diffDot->AddClass("hierarchy-vcs-diff-descendant");
    diffDot->Style()
        .Set(Style::BackgroundTint,
             hasDiff ? SceneDiffStateColorArgb(state) : kDescendantOnlyDotColor)
        .Set(Style::Display, DisplayMode::Flex);
    if (hasDiff)
    {
        if (liveAdded)
        {
            const SceneObjectDiff object = MakeLiveAddedDiff(entity);
            diffDot->SetTooltip(DiffTooltip(ProviderName(), object, hasDescendantDiff ? &descendants : nullptr));
        }
        else
        {
            diffDot->SetTooltip(DiffTooltip(ProviderName(), *diff, hasDescendantDiff ? &descendants : nullptr));
        }
    }
    else
    {
        const auto* name =
            m_Panel.m_World
                ? m_Panel.m_World->GetComponent<Components::Name>(entity)
                : nullptr;
        diffDot->SetTooltip(
            DescendantTooltip(ProviderName(), name ? name->View() : std::string_view{}, descendants));
    }
}

bool HierarchyVcsController::ShowContextMenu(TreeId id, float x, float y)
{
    m_AwaitedLockMenu.reset();
    if (IsGhostTreeId(id))
        ShowGhostContextMenu(id, x, y);
    else if (IsVcsRowControlPoint(x, y))
        ShowLockContextMenu(id, x, y);
    else
        return false;
    return true;
}

void HierarchyVcsController::ShowLockContextMenu(TreeId id, float x, float y)
{
    if (!m_Panel.m_Window || !m_Panel.m_World || id == 0 || id == kHierarchyRootTreeId)
        return;
    const ECS::EntityHandle handle = DecodeHierarchyTreeId(id);
    if (!handle.IsValid() || !m_Panel.m_World->IsValid(handle))
        return;

    SceneVersionControl* scene = SceneState();
    const auto* tag = m_Panel.m_World->GetComponent<Components::SceneEntityTag>(handle);
    const SceneVersionControl::EntityAnswer saved =
        scene && tag ? scene->FindEntity(tag->View()) : SceneVersionControl::EntityAnswer{};
    if (saved.IsReading)
    {
        // A job reads the base values, which decide whether the menu offers a revert. The menu opens when they come.
        m_AwaitedLockMenu = AwaitedLockMenu{id, x, y, m_Panel.GetSelectionAnchor()};
        return;
    }

    if (!m_LockContextMenu)
        m_LockContextMenu = CreateContextMenu();
    if (!m_LockContextMenu)
        return;
    m_LockContextMenu->Clear();

    const bool locallyLocked = m_Panel.m_LockedEntities.count(handle) != 0;
    // The cached diff describes the scene file, which lags the world by every
    // unsaved edit. Revert claims to restore the entity, not the last save, so
    // it works from the live-overlaid diff.
    std::optional<SceneObjectDiff> revertDiff;
    if (saved.Diff)
    {
        SceneObjectDiff live = OverlaySceneDiffWithLiveValues(*saved.Diff, *m_Panel.m_World, handle);
        if (live.State != SceneDiffState::Unchanged)
            revertDiff = std::move(live);
    }
    else if (IsLiveAddedEntity(handle))
        revertDiff = MakeLiveAddedDiff(handle);
    if (revertDiff)
    {
        m_LockContextMenu->AddItem(
            0, "Revert Entity to Baseline", kCmdRevertEntityToBaseline);
        m_LockContextMenu->SetItemIcon(kCmdRevertEntityToBaseline, EditorIcons::kReset);
        m_LockContextMenu->AddSeparator(0);
    }
    m_LockContextMenu->AddItem(
        0, locallyLocked ? "Unlock Entity" : "Lock Entity", kCmdLockEntity);
    m_LockContextMenu->SetItemIcon(kCmdLockEntity,
                                   locallyLocked ? EditorIcons::kLockOpen : EditorIcons::kLockClosed);
    const VCSLockInfo lock = scene ? scene->Lock() : VCSLockInfo{};
    if (lock.State != VCSLockState::Unsupported)
    {
        m_LockContextMenu->AddSeparator(0);
        if (lock.CanAcquire)
        {
            m_LockContextMenu->AddItem(0, "Lock Scene File", kCmdLockSceneAcquire);
            m_LockContextMenu->SetItemIcon(kCmdLockSceneAcquire, EditorIcons::kLockClosed);
        }
        if (lock.CanRelease)
        {
            m_LockContextMenu->AddItem(0, "Unlock Scene File", kCmdLockSceneRelease);
            m_LockContextMenu->SetItemIcon(kCmdLockSceneRelease, EditorIcons::kLockOpen);
        }
        if (lock.CanRequest)
        {
            m_LockContextMenu->AddItem(0, "Request Scene Lock", kCmdLockSceneRequest);
            m_LockContextMenu->SetItemIcon(kCmdLockSceneRequest, EditorIcons::kLockClosed);
        }
        if (lock.State == VCSLockState::LockedByOthers)
        {
            const std::string owner = lock.Owner.empty() ? "another user" : lock.Owner;
            m_LockContextMenu->AddItem(
                0, "Locked by " + owner, 0, MenuItemFlag_Disabled);
        }
        m_LockContextMenu->AddItem(
            0, "Refresh Lock Status", kCmdLockSceneRefresh);
        m_LockContextMenu->SetItemIcon(kCmdLockSceneRefresh, EditorIcons::kReset);
    }

    m_LockContextMenu->SetCommandHandler([this, handle, revertDiff](uint32_t command)
    {
        if (command == kCmdRevertEntityToBaseline && revertDiff)
        {
            RevertEntityToBaseline(handle, *revertDiff);
            return;
        }
        if (command == kCmdLockEntity)
        {
            if (m_Panel.m_LockedEntities.count(handle))
                m_Panel.m_LockedEntities.erase(handle);
            else
                m_Panel.m_LockedEntities.insert(handle);
        }
        else if (SceneVersionControl* lockedScene = SceneState())
        {
            if (command == kCmdLockSceneAcquire)
                lockedScene->RunLockAction(SceneLockAction::Acquire);
            else if (command == kCmdLockSceneRelease)
                lockedScene->RunLockAction(SceneLockAction::Release);
            else if (command == kCmdLockSceneRequest)
                lockedScene->RunLockAction(SceneLockAction::Request);
            else if (command == kCmdLockSceneRefresh)
                lockedScene->RefreshLock();
        }
        RefreshLiveState();
    });
    m_LockContextMenu->Show(
        m_Panel.m_Window, static_cast<int>(x), static_cast<int>(y));
}

void HierarchyVcsController::OpenAwaitedLockMenu()
{
    const auto menu = std::exchange(m_AwaitedLockMenu, std::nullopt);
    if (menu && menu->SelectionAnchor == m_Panel.GetSelectionAnchor())
        ShowLockContextMenu(menu->Id, menu->X, menu->Y);
}

const SceneObjectDiff* HierarchyVcsController::FindEntityDiff(
    ECS::EntityHandle entity) const
{
    if (!m_Panel.m_World || !entity.IsValid() ||
        !m_Panel.m_World->IsValid(entity))
        return nullptr;
    const auto* tag =
        m_Panel.m_World->GetComponent<Components::SceneEntityTag>(entity);
    if (!tag || tag->View().empty())
        return nullptr;
    return FindChange(EntityStableKey(tag->View()));
}

bool HierarchyVcsController::IsLiveAddedEntity(
    ECS::EntityHandle entity) const
{
    if (!IsEditMode() || !m_Panel.m_World || !entity.IsValid() ||
        !m_Panel.m_World->IsValid(entity) || ProviderName().empty() ||
        m_Panel.m_World->HasComponent<Components::RuntimeOnlyEntity>(entity))
        return false;
    const auto* tag =
        m_Panel.m_World->GetComponent<Components::SceneEntityTag>(entity);
    return !tag || tag->View().empty();
}

SceneObjectDiff HierarchyVcsController::MakeLiveAddedDiff(
    ECS::EntityHandle entity) const
{
    SceneObjectDiff object{};
    object.IsEntity = true;
    object.State = SceneDiffState::Added;
    if (m_Panel.m_World)
        if (const auto* name =
                m_Panel.m_World->GetComponent<Components::Name>(entity))
            object.CurrentLabel = name->View();
    return object;
}

void HierarchyVcsController::RevertEntityToBaseline(
    ECS::EntityHandle entity, const SceneObjectDiff& object)
{
    if (!m_Panel.m_World || !entity.IsValid() ||
        !m_Panel.m_World->IsValid(entity))
        return;
    std::string error;
    if (!Editor::RevertEntityToBaseline(*m_Panel.m_World, entity, object, m_Panel.m_Undo,
                                        m_Panel.m_ChangeNotifications, error))
    {
        Logger::Log::Warning(
            "Hierarchy scene diff: failed to revert entity '{}': {}",
            object.CurrentLabel.empty() ? object.OriginalLabel
                                        : object.CurrentLabel,
            error);
        return;
    }
    RefreshLiveState();
}

void HierarchyVcsController::RestoreGhostEntity(const std::string& stableKey)
{
    if (m_Panel.m_Undo)
        m_Panel.m_Undo->CommitPendingEdit();

    if (!m_Panel.m_World)
        return;
    const SceneObjectDiff* removed = FindChange(stableKey);
    if (!removed || removed->State != SceneDiffState::Removed)
        return;
    const SceneObjectDiff object = *removed;

    ECS::World& world = *m_Panel.m_World;
    const std::string sceneId(SceneIdOfKey(object.StableKey));
    // A stale row can outlive the entity it describes by a frame; restoring
    // through it must not mint a second copy.
    if (FindEntityBySceneId(world, sceneId).IsValid())
    {
        Logger::Log::Warning(
            "Hierarchy scene diff: '{}' is already in the scene; not restoring a second copy",
            object.OriginalLabel.empty() ? sceneId : std::string_view(object.OriginalLabel));
        Refresh();
        return;
    }
    const std::vector<uint8_t> before = StepCapture(world).WholeWorld();

    ECS::EntityHandle entity;
    std::string error;
    const bool applied = CreateEntityOfBaseline(world, object, entity, error);
    world.ProcessCommands();
    if (!applied)
    {
        world.DeserializeWorld(before);
        world.ProcessCommands();
        Logger::Log::Warning(
            "Hierarchy scene diff: failed to restore entity '{}': {}",
            object.OriginalLabel, error);
        return;
    }

    // Before the notification below, which starts a new scan: the ghost goes in this frame.
    m_GhostScan.Record(sceneId, entity);
    RebuildGhostRows();

    const std::vector<uint8_t> after = StepCapture(world).WholeWorld();
    if (before == after)
        return;
    if (m_Panel.m_Undo)
        m_Panel.m_Undo->CommitAlreadyApplied(
            std::make_unique<WorldSnapshotCommand>(
                "Restore Entity from VCS Baseline", &world,
                m_Panel.m_ChangeNotifications, before, after),
            Editor::WorldStructureNotifier(m_Panel.m_ChangeNotifications, &world));
    else
        NotifyWorldStructure(m_Panel.m_ChangeNotifications, &world);
    RefreshLiveState();
}

void HierarchyVcsController::FindGhostRows()
{
    m_GhostScan.Stop();
    const SceneVersionControl* scene = SceneState();
    const SceneChanges* changes = scene ? scene->Changes() : nullptr;
    if (!changes || changes->RemovedKeys.empty() || !m_Panel.m_World || !AreVcsSceneDiffIndicatorsVisible())
    {
        m_GhostStableKeys.clear();
        m_Panel.SetGhostRows({});
        return;
    }

    // The file diff lags the world: an entity restored from the base (or brought back by an undo) is still Removed on
    // disk until the next save, and a ghost beside the live row would offer to restore a second copy. So the scan
    // looks for each removed entity, and for the live parent that its ghost goes under.
    std::vector<std::string_view> sceneIds;
    sceneIds.reserve(changes->RemovedKeys.size() * 2);
    for (const std::string& key : changes->RemovedKeys)
    {
        sceneIds.push_back(SceneIdOfKey(key));
        if (const SceneObjectDiff* object = FindChange(key); object && !object->OriginalParent.empty())
            sceneIds.push_back(object->OriginalParent);
    }
    m_GhostScan.Start(*m_Panel.m_World, sceneIds);
    if (!m_GhostScan.IsRunning())
        RebuildGhostRows();
}

void HierarchyVcsController::RebuildGhostRows()
{
    m_GhostStableKeys.clear();
    const SceneVersionControl* scene = SceneState();
    const SceneChanges* changes = scene ? scene->Changes() : nullptr;
    if (!changes)
    {
        m_Panel.SetGhostRows({});
        return;
    }

    // In key order, so the rows keep a deterministic order across rebuilds (the baseline's file order is lost;
    // subtree shape comes from parent nesting, not from this order).
    std::vector<const SceneObjectDiff*> removed;
    for (const std::string& key : changes->RemovedKeys)
        if (!m_GhostScan.Find(SceneIdOfKey(key)).IsValid())
            removed.push_back(FindChange(key));

    // A removed entity's baseline parent may itself be removed; resolving the
    // ghost ids first lets a whole deleted subtree nest under its own root.
    FastHashMap<std::string_view, TreeId, StringHash> ghostIdByStableKey;
    m_GhostStableKeys.reserve(removed.size());
    for (const SceneObjectDiff* object : removed)
    {
        ghostIdByStableKey.emplace(
            object->StableKey,
            MakeGhostTreeId(static_cast<uint32_t>(m_GhostStableKeys.size())));
        m_GhostStableKeys.push_back(object->StableKey);
    }

    std::vector<HierarchyPanel::GhostRow> rows;
    rows.reserve(removed.size());
    for (const SceneObjectDiff* object : removed)
    {
        HierarchyPanel::GhostRow row;
        row.Id = ghostIdByStableKey[object->StableKey];
        row.Label = object->OriginalLabel.empty() ? object->StableKey
                                                  : object->OriginalLabel;
        row.ParentId = kHierarchyRootTreeId;
        if (!object->OriginalParent.empty())
        {
            if (const auto ghost = ghostIdByStableKey.find(EntityStableKey(object->OriginalParent));
                ghost != ghostIdByStableKey.end())
                row.ParentId = ghost->second;
            else if (const ECS::EntityHandle live = m_GhostScan.Find(object->OriginalParent); live.IsValid())
                row.ParentId = EncodeHierarchyTreeId(live);
        }
        rows.push_back(std::move(row));
    }
    m_Panel.SetGhostRows(std::move(rows));
}

void HierarchyVcsController::DecorateGhostRow(TreeId id, UIElement& row)
{
    row.AddClass("hierarchy-ghost-row");
    row.AddClass("has-vcs-diff");

    UIElement* dot = nullptr;
    for (const auto& child : row.GetChildren())
        if (child && child->HasClass("hierarchy-vcs-diff-dot"))
        {
            dot = child.get();
            break;
        }
    if (!dot)
    {
        auto created = std::make_unique<UIElement>();
        created->AddClass("hierarchy-vcs-diff-dot");
        dot = created.get();
        row.AddChild(std::move(created));
    }
    dot->RemoveClass("hierarchy-vcs-diff-added");
    dot->RemoveClass("hierarchy-vcs-diff-modified");
    dot->RemoveClass("hierarchy-vcs-diff-descendant");
    dot->AddClass("hierarchy-vcs-diff-removed");
    dot->Style()
        .Set(Style::BackgroundTint, SceneDiffStateColorArgb(SceneDiffState::Removed))
        .Set(Style::Display, DisplayMode::Flex);

    const uint32_t index = GhostTreeIdIndex(id);
    const SceneObjectDiff* object = index < m_GhostStableKeys.size() ? FindChange(m_GhostStableKeys[index]) : nullptr;
    if (object)
        dot->SetTooltip(DiffTooltip(ProviderName(), *object, nullptr));
}

void HierarchyVcsController::ShowGhostContextMenu(TreeId id, float x, float y)
{
    const uint32_t index = GhostTreeIdIndex(id);
    if (!m_Panel.m_Window || index >= m_GhostStableKeys.size())
        return;

    if (!m_LockContextMenu)
        m_LockContextMenu = CreateContextMenu();
    if (!m_LockContextMenu)
        return;
    m_LockContextMenu->Clear();
    m_LockContextMenu->AddItem(0, "Restore Entity from Baseline",
                               kCmdRestoreGhostEntity);
    m_LockContextMenu->SetItemIcon(kCmdRestoreGhostEntity, EditorIcons::kReset);
    // The key, not the row id: a new answer while the menu is open gives the row ids to other entities.
    m_LockContextMenu->SetCommandHandler([this, stableKey = m_GhostStableKeys[index]](uint32_t command)
    {
        if (command == kCmdRestoreGhostEntity)
            RestoreGhostEntity(stableKey);
    });
    m_LockContextMenu->Show(m_Panel.m_Window, static_cast<int>(x),
                            static_cast<int>(y));
}

SceneChangeCounts HierarchyVcsController::DescendantCounts(ECS::EntityHandle entity) const
{
    SceneChangeCounts counts{};
    const SceneVersionControl* scene = SceneState();
    const SceneChanges* changes = scene ? scene->Changes() : nullptr;
    const auto* tag = m_Panel.m_World ? m_Panel.m_World->GetComponent<Components::SceneEntityTag>(entity) : nullptr;
    if (changes && tag)
        if (const auto saved = changes->DescendantCounts.find(tag->View()); saved != changes->DescendantCounts.end())
            counts = saved->second;
    if (const auto unsaved = m_UnsavedDescendants.find(entity); unsaved != m_UnsavedDescendants.end())
        counts[0] += unsaved->second;
    return counts;
}

void HierarchyVcsController::CountUnsavedDescendants()
{
    m_UnsavedDescendants.clear();
    if (!m_Panel.m_World || ProviderName().empty())
        return;

    // An entity gets its scene id at its first save. The query reads the archetypes without one, so its cost follows
    // the unsaved entities, not the scene.
    std::vector<ECS::EntityHandle> unsaved;
    m_Panel.m_World->Query<ECS::Read<Components::Parent>>()
        .Without<Components::SceneEntityTag, Components::RuntimeOnlyEntity>()
        .IncludeDisabled()
        .Each([&unsaved](ECS::EntityHandle entity, const Components::Parent&) { unsaved.push_back(entity); });

    FastHashSet<ECS::EntityHandle, ECS::EntityHandleHash> visited;
    for (const ECS::EntityHandle entity : unsaved)
    {
        visited.clear();
        for (ECS::EntityHandle parent = EffectiveParent(*m_Panel.m_World, entity);
             parent.IsValid() && visited.insert(parent).second; parent = EffectiveParent(*m_Panel.m_World, parent))
            ++m_UnsavedDescendants[parent];
    }
}

void HierarchyVcsController::Update()
{
    if (!IsEditMode() || !m_Panel.m_World)
        return;
    if (m_GhostScan.Step(*m_Panel.m_World, kGhostScanEntitiesPerFrame))
    {
        RebuildGhostRows();
        RefreshLiveState();
    }
}

bool HierarchyVcsController::IsVcsRowControlPoint(float x, float y) const
{
    const auto contains = [x, y](const UIElement& element)
    {
        const float width = element.GetLayoutWidth();
        const float height = element.GetLayoutHeight();
        if (width <= 0.0f || height <= 0.0f)
            return false;
        const float left = element.GetLayoutX();
        const float top = element.GetLayoutY();
        return x >= left && x < left + width && y >= top && y < top + height;
    };

    if (!m_Panel.m_Tree)
        return false;
    std::vector<TreeId> held;
    m_Panel.m_Tree->CollectBoundIds(held);
    for (const TreeId id : held)
    {
        const UIElement* row = m_Panel.m_Tree->FindBoundRow(id);
        if (!row || !contains(*row))
            continue;
        for (const auto& child : row->GetChildren())
        {
            if (!child)
                continue;
            const bool isVcsControl = child->HasClass("tree-row-lock") ||
                                      child->HasClass("hierarchy-vcs-diff-dot");
            if (isVcsControl && contains(*child))
                return true;
        }
        // The point is inside this row and not on one of its VCS controls; no
        // other row can contain it.
        return false;
    }
    return false;
}

} // namespace GameEngine::Editor
