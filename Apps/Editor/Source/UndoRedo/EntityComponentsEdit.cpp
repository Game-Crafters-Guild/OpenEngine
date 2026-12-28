#include "UndoRedo/EntityComponentsEdit.h"

#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/SceneEntityTag.h"
#include "Components/Spline/SplineComponent.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Editor/Entities/EntityDisplayName.h"
#include "Editor/Hierarchy/HierarchyOrdering.h"
#include "EditorChangeNotifications.h"
#include "Logger/Logger.h"
#include "Scene/ComponentLayoutMigration.h"
#include "Scene/KeptComponentResolver.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Types/StringUtils.h"
#include "UndoRedo/History/HistoryValueFormatter.h"
#include "UndoRedo/IEditorCommand.h"
#include "UndoRedo/SavedReferences.h"
#include "UndoRedo/UndoCompoundScope.h"
#include "UndoRedo/UndoRedoService.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{

namespace
{

using ComponentBytes = std::vector<std::uint8_t>;

// The type in the notice of a change of kept components, which have no type.
constexpr ECS::ComponentTypeId kNoComponentType = 0;

// One component the edit touched: its state before and after, absent on the side where the
// entity did not carry it.
struct ComponentChange
{
    ECS::ComponentTypeId TypeId = 0;
    std::optional<ComponentState> Before;
    std::optional<ComponentState> After;
};

using ComponentSide = std::optional<ComponentState> ComponentChange::*;

using KeptComponents = std::vector<ECS::PreservedComponent>;

// The component of `kept` with the name and the place of `component`, which is one of `owner`, or null. An entity keeps
// two components of one name when an entity id in them names two entities: the first belongs to the first.
template <typename TKept>
auto* FindSameKept(TKept& kept, const KeptComponents& owner, const ECS::PreservedComponent& component)
{
    const auto hasName = [&component](const ECS::PreservedComponent& candidate)
    { return EqualsIgnoreCase(candidate.Name, component.Name); };
    auto place = std::count_if(owner.data(), &component, hasName);
    const auto same = std::ranges::find_if(kept, [&place, &hasName](const ECS::PreservedComponent& candidate)
                                           { return hasName(candidate) && place-- == 0; });
    return same == kept.end() ? nullptr : &*same;
}

// The value of the line `property` of `component`, in any letter case, or null.
const std::string* FindKeptValue(const ECS::PreservedComponent& component, std::string_view property)
{
    const auto line = std::ranges::find_if(component.Props, [property](const auto& candidate)
                                           { return EqualsIgnoreCase(candidate.first, property); });
    return line == component.Props.end() ? nullptr : &line->second;
}

// Whether `property` has the same value in both, or in neither.
bool HasSameLine(const ECS::PreservedComponent& first, const ECS::PreservedComponent& second, std::string_view property)
{
    const std::string* a = FindKeptValue(first, property);
    const std::string* b = FindKeptValue(second, property);
    return a && b ? *a == *b : a == b;
}

// The lines that differ between the kept components of two captures, as a step of the history names and describes them.
struct KeptLineChange
{
    std::string Label; // "Health.Value", or "Health" for a component without lines
    std::string Description;
};

std::vector<KeptLineChange> DiffKeptComponents(const KeptComponents& before, const KeptComponents& after)
{
    std::vector<KeptLineChange> changes;
    const auto addLines = [&changes](const ECS::PreservedComponent& component, const ECS::PreservedComponent* other,
                                     bool isBefore)
    {
        if (component.Props.empty() && !other)
            changes.push_back({component.Name, component.Name + (isBefore ? ": removed" : ": added")});
        for (const auto& [property, value] : component.Props)
        {
            const std::string* otherValue = other ? FindKeptValue(*other, property) : nullptr;
            // The pass over `before` has the lines that both sides hold.
            if (otherValue && (!isBefore || *otherValue == value))
                continue;
            const std::string label = component.Name + "." + property;
            const std::string from = isBefore ? value : std::string("(none)");
            const std::string to = !isBefore ? value : otherValue ? *otherValue : std::string("(none)");
            changes.push_back({label, label + ": " + from + " -> " + to});
        }
    };
    for (const ECS::PreservedComponent& component : before)
        addLines(component, FindSameKept(after, before, component), true);
    for (const ECS::PreservedComponent& component : after)
        addLines(component, FindSameKept(before, after, component), false);
    return changes;
}

// The kept lines of fields that only one side of `change` has, as a step of the history names and describes them.
std::vector<KeptLineChange> DiffKeptFields(const ComponentChange& change)
{
    std::vector<KeptLineChange> changes;
    if (!change.Before || !change.After)
        return changes;
    const auto addLinesOf = [&changes](const std::vector<ECS::PreservedField>& lines,
                                       const std::vector<ECS::PreservedField>& others, bool isBefore)
    {
        for (const ECS::PreservedField& line : lines)
        {
            const auto isOfItsField = [&line](const ECS::PreservedField& other)
            { return EqualsIgnoreCase(other.Field, line.Field); };
            if (std::ranges::none_of(others, isOfItsField))
                changes.push_back({line.Field, isBefore ? line.Field + ": " + line.RawText + " -> (none)"
                                                        : line.Field + ": (none) -> " + line.RawText});
        }
    };
    addLinesOf(change.Before->Lines, change.After->Lines, true);
    addLinesOf(change.After->Lines, change.Before->Lines, false);
    return changes;
}

// Gives `entity` the lines of `entered` in the place of those of `left`. A line that both sides have stays as the user
// has it now, and so does a component that a reload made of the lines since.
void RestoreKeptComponents(ECS::World& world, ECS::EntityHandle entity, const KeptComponents& left,
                           const KeptComponents& entered)
{
    ECS::UnresolvedComponentStore& store = world.GetUnresolvedComponents();
    KeptComponents& live = store.Map()[entity];
    // From the last to the first, so that a removal changes the place of none that is still to come.
    for (const ECS::PreservedComponent& component : std::views::reverse(left))
    {
        if (FindSameKept(entered, left, component))
            continue;
        if (const ECS::PreservedComponent* now = FindSameKept(live, left, component))
        {
            live.erase(live.begin() + (now - live.data()));
            continue;
        }
        const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find(component.Name);
        if (schema && world.HasComponent(entity, schema->GetOwnedComponentType()))
            Logger::Log::Warning("Undo or redo: a reload made the component '{}' of '{}' from the lines that this step "
                                 "takes away. The component stays. Remove it in the Inspector if you do not want it",
                                 component.Name, EntityDisplayName(world, entity));
    }
    for (const ECS::PreservedComponent& component : entered)
    {
        const ECS::PreservedComponent* previous = FindSameKept(left, entered, component);
        if (!previous)
        {
            store.Add(entity, component);
            continue;
        }
        ECS::PreservedComponent changed = component;
        std::erase_if(changed.Props, [previous, &component](const auto& line)
                      { return HasSameLine(*previous, component, line.first); });
        ECS::PreservedComponent* now = FindSameKept(live, entered, component);
        if (now)
            std::erase_if(now->Props, [previous, &component](const auto& line)
                          { return FindKeptValue(*previous, line.first) && !FindKeptValue(component, line.first); });
        if (changed.Props.empty())
            continue;
        if (now)
            now->TakeLines(std::move(changed));
        else
            store.Add(entity, std::move(changed));
    }
    if (live.empty())
        store.Map().erase(entity);
}

// Gives the side `left` of a step the lines that `entity` has now, before the step goes to the side `entered`: the
// Inspector changes them without a step. A line that the step did not change needs no value.
void TakeLeftKeptLines(const ECS::World& world, ECS::EntityHandle entity, KeptComponents& left,
                       const KeptComponents& entered)
{
    const ECS::UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
    if (!store || !store->Map().contains(entity))
        return;
    for (ECS::PreservedComponent& component : left)
    {
        const ECS::PreservedComponent* now = FindSameKept(store->Map().at(entity), left, component);
        const ECS::PreservedComponent* other = FindSameKept(entered, left, component);
        if (now && !other)
            component = *now;
        if (!now || !other)
            continue;
        for (auto& [property, value] : component.Props)
            if (const std::string* live = FindKeptValue(*now, property);
                live && !HasSameLine(component, *other, property))
                value = *live;
    }
}

// The bytes of a side of a change; empty when the entity did not have the component there.
std::span<std::uint8_t> BytesOf(std::optional<ComponentState>& state)
{
    return state ? std::span(state->Bytes) : std::span<std::uint8_t>();
}

// The spline of `entity` when `typeId` is the component that names it.
CopiedSpline SplineOfComponent(const ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId)
{
    return typeId == ECS::GetComponentTypeId<Components::SplineComponent>() ? CopiedSpline::Of(world, entity)
                                                                           : CopiedSpline{};
}

// The components whose presence, bytes, kept lines or spline differ between two captures of one entity at one layout
// revision.
std::vector<ComponentChange> DiffEntityComponents(const EntityComponentBytes& before, const EntityComponentBytes& after)
{
    std::vector<ComponentChange> changes;
    auto b = before.Components.begin();
    auto a = after.Components.begin();
    while (b != before.Components.end() || a != after.Components.end())
    {
        if (a == after.Components.end() || (b != before.Components.end() && b->first < a->first))
        {
            changes.push_back({b->first, b->second, std::nullopt});
            ++b;
        }
        else if (b == before.Components.end() || a->first < b->first)
        {
            changes.push_back({a->first, std::nullopt, a->second});
            ++a;
        }
        else
        {
            if (!ECS::ComponentFieldBytesEqual(a->first, b->second.Bytes, a->second.Bytes) ||
                b->second.Lines != a->second.Lines || b->second.Spline != a->second.Spline)
            {
                changes.push_back({a->first, b->second, a->second});
                // Points can change without a step, as when the prefab file of an instance changes. A step that did not
                // change them leaves them as they are.
                if (b->second.Spline == a->second.Spline)
                    changes.back().Before->Spline = changes.back().After->Spline = {};
            }
            ++b;
            ++a;
        }
    }
    return changes;
}

bool WriteComponentChange(ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId,
                           const std::optional<ComponentState>& state)
{
    if (state)
    {
        if (!world.ApplyComponentBytesImmediate(entity, typeId, state->Bytes))
            return false;
        state->Spline.WriteTo(world, entity);
        return true;
    }
    return !world.HasComponent(entity, typeId) || world.RemoveComponentByTypeIdImmediate(entity, typeId);
}

void NotifyComponentChanges(ECS::World& world, ECS::EntityHandle entity,
                            const std::vector<ComponentChange>& changes, bool changesKept,
                            EditorChangeNotifications* notifications)
{
    if (!notifications)
        return;
    for (const ComponentChange& change : changes)
        notifications->NotifyComponentChanged({&world, entity, change.TypeId, EditChangeKind::UndoRedo});
    if (changesKept)
        notifications->NotifyComponentChanged({&world, entity, kNoComponentType, EditChangeKind::UndoRedo});
    // The Hierarchy reads the parent links again only when the structure of the world changes.
    if (std::ranges::find(changes, ECS::GetComponentTypeId<Components::Parent>(), &ComponentChange::TypeId) !=
        changes.end())
        NotifyWorldStructure(notifications, &world);
}

// The kept lines of a side of a change; none when the entity did not have the component there.
std::span<const ECS::PreservedField> LinesOf(const std::optional<ComponentState>& state)
{
    return state ? std::span<const ECS::PreservedField>(state->Lines) : std::span<const ECS::PreservedField>();
}

// Takes away the kept lines that only the other side of `change` has, and gives back those that only `side` has. The
// lines of `side` are of the layout at `layout`. A line that the change did not touch stays as the user has it now.
void RestoreLines(ECS::World& world, ECS::EntityHandle entity, const ComponentChange& change, ComponentSide side,
                  ECS::ComponentLayoutRevision layout)
{
    const auto lines = LinesOf(change.*side);
    const auto others = LinesOf(side == &ComponentChange::Before ? change.After : change.Before);
    for (const ECS::PreservedField& line : others)
    {
        if (std::find(lines.begin(), lines.end(), line) == lines.end())
            (void)world.GetUnresolvedComponents().DiscardField(entity, change.TypeId, line.Field);
    }
    for (const ECS::PreservedField& line : lines)
    {
        if (std::find(others.begin(), others.end(), line) == others.end())
            ECS::RestoreKeptLine(world, entity, layout, line);
    }
}

// `bytes` of the component `typeId` of `entity`, captured at `layout`, in the layout that the type has now
// (ECS::StoredBytesInCurrentLayout).
bool BytesInCurrentLayout(const ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId,
                          ECS::ComponentLayoutRevision layout, std::span<const std::uint8_t> bytes,
                          ComponentBytes& remapped, ECS::StoredRestoreLog& log)
{
    ComponentBytes live;
    if (layout != ECS::CurrentLayoutRevision())
        (void)world.CaptureComponentBytes(entity, typeId, live);
    return ECS::StoredBytesInCurrentLayout(typeId, layout, bytes, remapped, &log, live);
}

// Points `changes` at the same `side` values in the layout each type has now. `remapped` holds a copy when a layout
// changed since `layout`. The kept lines stay in the old one. False when a value cannot be mapped.
bool ChangesInCurrentLayout(const ECS::World& world, ECS::EntityHandle entity, ECS::ComponentLayoutRevision layout,
                            ComponentSide side,
                            const std::vector<ComponentChange>*& changes, std::vector<ComponentChange>& remapped)
{
    ECS::StoredRestoreLog log{.KeepsValuesInScene = true};
    for (std::size_t index = 0; index < changes->size(); ++index)
    {
        const std::optional<ComponentState>& stored = (*changes)[index].*side;
        if (!stored)
            continue;
        ComponentBytes current;
        if (!BytesInCurrentLayout(world, entity, (*changes)[index].TypeId, layout, stored->Bytes, current, log))
            return false;
        if (current.empty())
            continue;
        if (remapped.empty())
        {
            remapped = *changes;
            changes = &remapped;
        }
        (remapped[index].*side)->Bytes = std::move(current);
    }
    return true;
}

// The kept components of the side that a restore leaves and of the one that it enters.
struct KeptSides
{
    const KeptComponents& Left;
    const KeptComponents& Entered;
};

// Validate every payload before writing and restore prior values if a write fails. `layout` is that of the kept lines.
// `stored` are the components of `side` as they were captured, for the values whose field is gone since.
bool ApplyComponentChanges(ECS::World& world, ECS::EntityHandle entity, const std::vector<ComponentChange>& changes,
                           ComponentSide side, const KeptSides& kept, ECS::ComponentLayoutRevision layout,
                           std::span<const ECS::StoredComponent> stored, EditorChangeNotifications* notifications)
{
    if (!world.IsValid(entity))
        return false;
    std::vector<std::optional<ComponentState>> before;
    before.reserve(changes.size());
    for (const ComponentChange& change : changes)
    {
        // A type whose module is not loaded has no handler; the world compares the size when it writes the bytes.
        const auto* handler = ECS::ComponentRegistry::GetHandler(change.TypeId);
        const auto& state = change.*side;
        if (handler && state && state->Bytes.size() != handler->GetComponentSize())
            return false;
        ComponentState current;
        if (world.CaptureComponentBytes(entity, change.TypeId, current.Bytes))
        {
            current.Lines = ECS::CaptureKeptLines(world, entity, change.TypeId);
            current.Spline = SplineOfComponent(world, entity, change.TypeId);
            before.emplace_back(std::move(current));
        }
        else if (world.HasComponent(entity, change.TypeId))
            return false;
        else
            before.emplace_back(std::nullopt);
    }
    for (std::size_t index = 0; index < changes.size(); ++index)
    {
        const auto& change = changes[index];
        if (WriteComponentChange(world, entity, change.TypeId, change.*side))
            continue;
        while (index > 0)
        {
            --index;
            WriteComponentChange(world, entity, changes[index].TypeId, before[index]);
            RestoreLines(world, entity, {changes[index].TypeId, before[index], changes[index].*side},
                         &ComponentChange::Before, ECS::CurrentLayoutRevision());
        }
        return false;
    }
    bool hasLines = false;
    for (const ComponentChange& change : changes)
    {
        RestoreLines(world, entity, change, side, layout);
        hasLines |= change.*side && !(change.*side)->Lines.empty();
    }
    const bool changesKept = kept.Left != kept.Entered;
    if (changesKept)
        RestoreKeptComponents(world, entity, kept.Left, kept.Entered);
    if (Scene::KeepStoredValues(world, stored) || hasLines || changesKept)
        (void)Scene::ResolveKeptComponents(world); // a reload since can have brought the type or the field of a line
    NotifyComponentChanges(world, entity, changes, changesKept, notifications);
    return true;
}

class EntityComponentsEditCommand final : public IEditorCommand
{
public:
    EntityComponentsEditCommand(std::string label, ECS::World& world, ECS::EntityHandle entity,
                                EditorChangeNotifications* notifications, ECS::ComponentLayoutRevision layout,
                                std::vector<ComponentChange> changes, KeptComponents keptBefore,
                                KeptComponents keptAfter)
        : m_Label(std::move(label)),
          m_World(world),
          m_Entity(entity),
          m_Notifications(notifications),
          m_Layout(layout),
          m_Changes(std::move(changes)),
          m_KeptBefore(std::move(keptBefore)),
          m_KeptAfter(std::move(keptAfter))
    {
        std::vector<std::string> fields;
        for (const auto& change : m_Changes)
        {
            const ComponentBytes empty;
            const ComponentBytes& before = change.Before ? change.Before->Bytes : empty;
            const ComponentBytes& after = change.After ? change.After->Bytes : empty;
            for (std::string& field : HistoryValueFormatter::ChangedComponentFields(change.TypeId, before, after))
                if (std::find(fields.begin(), fields.end(), field) == fields.end())
                    fields.push_back(std::move(field));
            if (change.Before && change.After && change.Before->Spline != change.After->Spline)
                fields.push_back("Shape"); // the type, the loop or the points
            AddDescription(HistoryValueFormatter::DescribeComponent(change.TypeId, before, after));
            for (const KeptLineChange& line : DiffKeptFields(change))
            {
                // The value of the field tells the change of a line that a new value replaced.
                if (std::ranges::find(fields, line.Label) != fields.end())
                    continue;
                fields.push_back(line.Label);
                AddDescription(line.Description);
            }
        }
        const std::vector<KeptLineChange> keptLines = DiffKeptComponents(m_KeptBefore, m_KeptAfter);
        for (const KeptLineChange& change : keptLines)
        {
            fields.push_back(change.Label);
            AddDescription(change.Description);
        }
        const bool renames = keptLines.empty() &&
                             std::all_of(m_Changes.begin(), m_Changes.end(), [](const ComponentChange& change)
                                         { return change.TypeId == ECS::GetComponentTypeId<Components::Name>(); });
        m_Title = renames ? "Renamed: " + EntityDisplayName(world, entity)
                          : HistoryValueFormatter::Title(EntityDisplayName(world, entity), fields);
    }

    const char* GetName() const override { return m_Label.c_str(); }
    std::string GetDescription() const override { return m_Description; }
    std::string GetTitle() const override { return m_Title; }
    const char* GetTypeName() const override { return "EntityComponentsEditCommand"; }
    void Do() override { if (TryRedo() == ReplayResult::Written) NotifyReplay(); }
    void Undo() override { if (TryUndo() == ReplayResult::Written) NotifyReplay(); }
    ReplayResult TryUndo() override { return Apply(&ComponentChange::After, &ComponentChange::Before); }
    ReplayResult TryRedo() override { return Apply(&ComponentChange::Before, &ComponentChange::After); }
    void NotifyReplay() override
    {
        if (m_World.IsValid(m_Entity))
            NotifyComponentChanges(m_World, m_Entity, m_Changes, m_KeptBefore != m_KeptAfter, m_Notifications);
    }

private:
    // Adds the line `text` to the description; an empty one adds nothing.
    void AddDescription(const std::string& text)
    {
        if (!text.empty() && !m_Description.empty())
            m_Description += '\n';
        m_Description += text;
    }

    // An entity destroyed outside the history takes no write, and the step is passed over.
    ReplayResult Apply(ComponentSide left, ComponentSide entered)
    {
        if (!m_World.IsValid(m_Entity))
            return ReplayResult::PassedOver;
        std::vector<ECS::StoredComponent> stored;
        for (ComponentChange& change : m_Changes)
        {
            TakeSavedReferences(m_World, m_Entity, change.TypeId, BytesOf(change.*left), BytesOf(change.*entered));
            if (change.*entered)
                stored.push_back({m_Entity, change.TypeId, m_Layout, (change.*entered)->Bytes});
        }
        const bool entersBefore = entered == &ComponentChange::Before;
        KeptComponents& keptLeft = entersBefore ? m_KeptAfter : m_KeptBefore;
        const KeptComponents& keptEntered = entersBefore ? m_KeptBefore : m_KeptAfter;
        TakeLeftKeptLines(m_World, m_Entity, keptLeft, keptEntered);
        const std::vector<ComponentChange>* changes = &m_Changes;
        std::vector<ComponentChange> remapped;
        return ChangesInCurrentLayout(m_World, m_Entity, m_Layout, entered, changes, remapped) &&
                       ApplyComponentChanges(m_World, m_Entity, *changes, entered, {keptLeft, keptEntered}, m_Layout,
                                             stored, nullptr)
                   ? ReplayResult::Written
                   : ReplayResult::Refused;
    }

    std::string m_Label;
    std::string m_Description;
    std::string m_Title;
    ECS::World& m_World;
    ECS::EntityHandle m_Entity;
    EditorChangeNotifications* m_Notifications;
    ECS::ComponentLayoutRevision m_Layout; // of m_Changes
    std::vector<ComponentChange> m_Changes;
    KeptComponents m_KeptBefore; // both the same when the step changed no kept component
    KeptComponents m_KeptAfter;
};

// The components that `entity` carries now.
EntityComponentBytes ComponentsOf(const ECS::World& world, ECS::EntityHandle entity)
{
    EntityComponentBytes captured{ECS::CurrentLayoutRevision(), {}, {}};
    if (const ECS::UnresolvedComponentStore* store = world.TryGetUnresolvedComponents())
        if (const auto kept = store->Map().find(entity); kept != store->Map().end())
            captured.KeptComponents = kept->second;
    const ECS::Archetype* archetype = world.GetEntityArchetype(entity);
    if (!archetype)
        return captured;
    for (const ECS::ComponentTypeId typeId : archetype->GetSignature().GetComponents())
    {
        ComponentState state;
        if (!world.CaptureComponentBytes(entity, typeId, state.Bytes))
            continue;
        state.Lines = ECS::CaptureKeptLines(world, entity, typeId);
        state.Spline = SplineOfComponent(world, entity, typeId);
        captured.Components.emplace_back(typeId, std::move(state));
    }
    std::sort(captured.Components.begin(), captured.Components.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    return captured;
}

} // namespace

StepCapture::StepCapture(ECS::World& world) : m_World(world)
{
    GivePlacesToNewRows(world);
}

std::vector<std::uint8_t> StepCapture::WholeWorld() const
{
    return m_World.SerializeWorld();
}

EntityComponentBytes StepCapture::Entity(ECS::EntityHandle entity) const
{
    return ComponentsOf(m_World, entity);
}

void TakeKeptLines(const ECS::World& world, ECS::EntityHandle entity, EntityComponentBytes& captured)
{
    TakeLeftKeptLines(world, entity, captured.KeptComponents, {});
}

void RestoreEntityComponents(ECS::World& world, ECS::EntityHandle entity, const EntityComponentBytes& captured,
                             EditorChangeNotifications* notifications, ECS::StoredRestoreLog& log)
{
    log.KeepsValuesInScene = true;
    std::vector<ECS::StoredComponent> storedComponents;
    const EntityComponentBytes* target = &captured;
    EntityComponentBytes remapped; // a copy of `captured`, when the layout of one of its types changed
    for (std::size_t index = 0; index < captured.Components.size(); ++index)
    {
        const auto& [typeId, stored] = captured.Components[index];
        storedComponents.push_back({entity, typeId, captured.Layout, stored.Bytes});
        ComponentBytes current;
        if (!BytesInCurrentLayout(world, entity, typeId, captured.Layout, stored.Bytes, current, log))
            return;
        if (current.empty())
            continue;
        if (target == &captured)
        {
            remapped = captured;
            target = &remapped;
        }
        remapped.Components[index].second.Bytes = std::move(current);
    }
    const EntityComponentBytes now = ComponentsOf(world, entity);
    std::vector<ComponentChange> changes = DiffEntityComponents(now, *target);
    // Only a save gives a new scene id, and a save is no step of the history.
    std::erase_if(changes, [](const ComponentChange& change)
                  { return change.TypeId == ECS::GetComponentTypeId<Components::SceneEntityTag>(); });
    ApplyComponentChanges(world, entity, changes, &ComponentChange::After,
                          {now.KeptComponents, captured.KeptComponents}, captured.Layout, storedComponents,
                          notifications);
}

bool CommitEntityComponentsEdit(ECS::World& world, ECS::EntityHandle entity, UndoRedoService* undo,
                                EditorChangeNotifications* notifications, const std::string& label,
                                const std::function<bool()>& edit, const std::function<void()>& notify)
{
    if (!world.IsValid(entity))
        return false;
    const StepCapture step(world);
    EntityComponentBytes before = step.Entity(entity);
    ECS::StoredRestoreLog log; // of the restore after a refused or throwing edit
    bool applied = false;
    try
    {
        applied = edit();
    }
    catch (...)
    {
        RestoreEntityComponents(world, entity, before, notifications, log);
        throw;
    }
    if (!applied)
    {
        RestoreEntityComponents(world, entity, before, notifications, log);
        return false;
    }
    EntityComponentBytes after = step.Entity(entity);
    std::vector<ComponentChange> changes = DiffEntityComponents(before, after);
    const bool changesKept = before.KeptComponents != after.KeptComponents;
    if (changes.empty() && !changesKept)
        return applied;
    // The Inspector does not build its rows again by itself for a commit: a kept line has a notice above its field.
    std::vector<ECS::ComponentTypeId> typesWithOtherNotices;
    if (changesKept)
        typesWithOtherNotices.push_back(kNoComponentType);
    for (ComponentChange& change : changes)
    {
        if (!change.Before || !change.After)
            continue;
        if (ECS::EndReplacedLines(world, entity, change.TypeId))
            change.After->Lines = ECS::CaptureKeptLines(world, entity, change.TypeId);
        if (change.Before->Lines != change.After->Lines)
            typesWithOtherNotices.push_back(change.TypeId);
    }
    if (undo)
        undo->CommitAlreadyApplied(
            std::make_unique<EntityComponentsEditCommand>(label, world, entity, notifications, before.Layout,
                                                          std::move(changes), std::move(before.KeptComponents),
                                                          std::move(after.KeptComponents)),
            notify);
    else if (notify)
        notify();
    for (const ECS::ComponentTypeId typeId : typesWithOtherNotices)
        if (notifications && world.IsValid(entity))
            notifications->NotifyComponentChanged({&world, entity, typeId, EditChangeKind::InspectorRebuild});
    return applied;
}

bool CommitAnnouncedComponentsEdit(ECS::World& world, ECS::EntityHandle entity, UndoRedoService* undo,
                                   EditorChangeNotifications* notifications, const std::string& label,
                                   std::span<const ECS::ComponentTypeId> types, const std::function<bool()>& edit)
{
    const auto announce = [&]
    {
        for (const ECS::ComponentTypeId type : types)
            if (notifications)
                notifications->NotifyComponentChanged({&world, entity, type, EditChangeKind::Commit});
    };
    const UndoCompoundScope compound(undo, label);
    return CommitEntityComponentsEdit(world, entity, undo, notifications, label, edit, announce);
}

} // namespace GameEngine::Editor
