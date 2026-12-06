#include "Inspectors/EntityHeader/InspectorEntityNameField.h"

#include "Editor/Entities/EntityDisplayName.h"
#include "EditorChangeNotifications.h"
#include "InspectorRegistry.h"
#include "UndoRedo/History/HistoryReplayScope.h"
#include "UndoRedo/History/HistoryValueFormatter.h"
#include "UndoRedo/History/HistoryWorldRef.h"
#include "UndoRedo/UndoRedoService.h"

#include "Components/Name.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"

#include <cstdint>
#include <cstring>
#include <string>
#include <utility>

namespace GameEngine
{
namespace
{
constexpr std::size_t kMaxEntityNameBytes = sizeof(Components::Name::value) - 1;
constexpr const char* kRenameEntityLabel = "Rename Entity";

// What a rename step keeps: the world by its id and handle epoch, so a step never writes into a
// replaced world, and the entity.
struct EntityNameTarget
{
    Editor::HistoryWorldRef World;
    ECS::EntityHandle Entity{};
    Editor::EditorChangeNotifications* Notifications = nullptr;
};

// The world while the target's entity lives in it; null after the world was replaced or the entity destroyed.
ECS::World* ResolveEntityNameWorld(const EntityNameTarget& target)
{
    ECS::World* world = target.World.Resolve();
    return world && world->IsValid(target.Entity) ? world : nullptr;
}

bool IsEntityNameTargetLive(const EntityNameTarget& target)
{
    return ResolveEntityNameWorld(target) != nullptr;
}

// An entity with no Name captures as an empty snapshot.
bool CaptureEntityName(const EntityNameTarget& target, Editor::HistorySnapshotTarget::Snapshot& bytes)
{
    ECS::World* world = ResolveEntityNameWorld(target);
    if (!world)
        return false;
    bytes.clear();
    return !world->HasComponent<Components::Name>(target.Entity) ||
           world->CaptureComponentBytes(target.Entity, ECS::GetComponentTypeId<Components::Name>(), bytes);
}

// An empty snapshot removes the Name.
bool ApplyEntityName(const EntityNameTarget& target, const Editor::HistorySnapshotTarget::Snapshot& bytes)
{
    ECS::World* world = ResolveEntityNameWorld(target);
    if (!world)
        return false;
    if (bytes.empty())
    {
        world->RemoveComponentImmediate<Components::Name>(target.Entity);
        return true;
    }
    return world->ApplyComponentBytesImmediate(target.Entity, ECS::GetComponentTypeId<Components::Name>(), bytes);
}

// An undo or redo outside a history replay is the field's own write; it announces a Commit.
void NotifyEntityName(const EntityNameTarget& target, Editor::EditChangeKind kind)
{
    ECS::World* world = ResolveEntityNameWorld(target);
    if (!target.Notifications || !world)
        return;
    const auto changeKind = kind == Editor::EditChangeKind::UndoRedo && !Editor::HistoryReplayScope::IsActive()
        ? Editor::EditChangeKind::Commit : kind;
    target.Notifications->NotifyComponentChanged(
        {world, target.Entity, ECS::GetComponentTypeId<Components::Name>(), changeKind});
}

std::string DescribeEntityName(const EntityNameTarget&, const Editor::HistorySnapshotTarget::Snapshot& before,
                               const Editor::HistorySnapshotTarget::Snapshot& after)
{
    return Editor::HistoryValueFormatter::DescribeComponent(ECS::GetComponentTypeId<Components::Name>(), before, after);
}

// "Renamed: Key Light": the entity as it is named after the step.
std::string TitleEntityName(const EntityNameTarget& target, const Editor::HistorySnapshotTarget::Snapshot&,
                            const Editor::HistorySnapshotTarget::Snapshot&)
{
    const ECS::World* world = ResolveEntityNameWorld(target);
    return "Renamed: " +
           (world ? Editor::EntityDisplayName(*world, target.Entity) : Editor::EntityIdLabel(target.Entity));
}

Editor::HistorySnapshotTarget MakeEntityNameTarget(const InspectorContext& context)
{
    EntityNameTarget state{Editor::HistoryWorldRef(context.World), context.Entity, context.ChangeNotifications};
    return Editor::HistorySnapshotTarget(std::move(state), &CaptureEntityName, &ApplyEntityName, &NotifyEntityName,
                                         &DescribeEntityName, &IsEntityNameTargetLive, &TitleEntityName);
}
}

InspectorEntityNameField::InspectorEntityNameField(const InspectorContext& context,
                                                 std::function<void()> componentSetChanged)
    : m_World(context.World), m_Entity(context.Entity), m_Undo(context.Undo),
      m_Target(MakeEntityNameTarget(context)), m_InitialText(Editor::EntityDisplayName(*m_World, m_Entity)),
      m_ComponentSetChanged(std::move(componentSetChanged))
{
    m_Target.Capture(m_InitialName);
    if (context.Entities.size() > 1)
        m_SelectionSuffix = " (+" + std::to_string(context.Entities.size() - 1) + " more)";
    AddClass("inspector-header");
    SetValue(m_InitialText + m_SelectionSuffix);
    SetOnValueChanging([this](const std::string& text) { PreviewName(text); });
    SetOnCommit([this] { CommitName(); });
}

// A field rebuilt while the user types keeps what was typed: the open edit records.
InspectorEntityNameField::~InspectorEntityNameField()
{
    if (m_Edit)
        m_Edit.Commit();
}

void InspectorEntityNameField::ShowCurrentName()
{
    if (IsInFocusChain())
        return;
    const std::string text = Editor::EntityDisplayName(*m_World, m_Entity) + m_SelectionSuffix;
    if (GetValue() != text)
        SetValueWithoutNotify(text);
}

void InspectorEntityNameField::PreviewName(const std::string& text)
{
    std::string name = text;
    if (!m_SelectionSuffix.empty() && name.ends_with(m_SelectionSuffix))
        name.resize(name.size() - m_SelectionSuffix.size());
    if (name.size() > kMaxEntityNameBytes)
        name.resize(kMaxEntityNameBytes);
    Editor::HistorySnapshotTarget::Snapshot desired;
    if (name == m_InitialText)
        desired = m_InitialName;
    else
    {
        Components::Name value{};
        std::memcpy(value.value, name.data(), name.size());
        desired.resize(sizeof(value));
        std::memcpy(desired.data(), &value, sizeof(value));
    }
    Editor::HistorySnapshotTarget::Snapshot current;
    if (!m_Target.Capture(current) || current == desired)
        return;
    if (m_Undo)
    {
        // One typing session is one edit: it opens at the first change and records at CommitName.
        if (!m_Edit)
            m_Edit = m_Undo->BeginInteractiveEdit(kRenameEntityLabel, m_Target);
        if (!m_Edit)
            return;
        m_Edit.Preview([this, &desired] { ApplyName(desired); });
    }
    else
    {
        ApplyName(desired);
        m_Target.Notify(Editor::EditChangeKind::Commit);
    }
}

void InspectorEntityNameField::ApplyName(const Editor::HistorySnapshotTarget::Snapshot& bytes)
{
    const bool hadName = m_World->HasComponent<Components::Name>(m_Entity);
    if (m_Target.Apply(bytes) && hadName != m_World->HasComponent<Components::Name>(m_Entity) && m_ComponentSetChanged)
        m_ComponentSetChanged();
}

void InspectorEntityNameField::CommitName()
{
    PreviewName(GetTextInput()->GetValue());
    if (m_Edit)
        m_Edit.Commit();
    m_Edit = {};
    if (m_Target.Capture(m_InitialName))
    {
        const auto* name = m_World->GetComponent<Components::Name>(m_Entity);
        m_InitialText = name ? std::string(name->View()) : Editor::EntityDisplayName(*m_World, m_Entity);
    }
}
}
