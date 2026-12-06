#pragma once

#include "ECS/Component/ComponentFieldRegistry.h"
#include "Editor/Entities/EditorECSHelpers.h"
#include "InspectorRegistry.h"  // InspectorContext, used by GetAdditionalEntities below
#include "Inspectors/DefaultComponentInspector.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "Inspectors/InspectorOverrideRows.h"
#include "Mathematics/Interpolation.h"
#include "Scene/SceneSchemaRegistry.h"
#include "UndoRedo/History/HistoryComponentTargets.h"
#include "UndoRedo/UndoRedoService.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine
{
namespace InspectorDrag
{

/// The tooltip a component's header gives `fieldName` with a `// @ge-tooltip` marker, or null when
/// it gives none, for a hand-built row of a reflected component.
inline const char* ReflectedTooltip(ECS::ComponentTypeId typeId, std::string_view fieldName)
{
    const ECS::FieldInfo* field = ECS::ComponentFieldRegistry::FindField(typeId, fieldName);
    return field && !field->Tooltip.empty() ? field->Tooltip.data() : nullptr;
}

/// Extract additional entities from an InspectorContext (all except the primary entity).
inline std::vector<ECS::EntityHandle> GetAdditionalEntities(const InspectorContext& ctx)
{
    std::vector<ECS::EntityHandle> extras;
    for (auto& ent : ctx.Entities)
        if (ent != ctx.Entity) extras.push_back(ent);
    return extras;
}

/// The inspected entity's world when a callback runs, or null when the scene closed or the entity
/// is gone. For a callback that runs after the inspector is built (a pick, an answer).
inline ECS::World* LiveInspectedWorld(const InspectorContext& ctx)
{
    ECS::World* world = ctx.GetWorld ? ctx.GetWorld() : ctx.World;
    return world && ctx.Entity.IsValid() && world->IsValid(ctx.Entity) ? world : nullptr;
}

/// One component on one entity, in the snapshot format every component target shares.
template<typename TComponent>
inline Editor::UndoRedoService::SnapshotTarget MakeComponentSnapshotTarget(
    ECS::World* world, ECS::EntityHandle entity, Editor::EditorChangeNotifications* notifications)
{
    return Editor::MultiEntityUndo::MakeComponentSnapshotTarget(world, {entity}, ECS::GetComponentTypeId<TComponent>(),
                                                                notifications);
}

inline Editor::UndoRedoService::SnapshotTarget MakeComponentSnapshotTargetById(
    ECS::World* world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId,
    Editor::EditorChangeNotifications* notifications)
{
    return Editor::MultiEntityUndo::MakeComponentSnapshotTarget(world, {entity}, typeId, notifications);
}

/// One undo step over a component known only by its ComponentTypeId, on the primary entity and
/// its peers that carry it. For the reflection-driven default inspector's multi-selection edits.
inline Editor::UndoRedoService::SnapshotTarget MakeMultiComponentSnapshotTargetById(
    ECS::World* world, ECS::EntityHandle primary, const std::vector<ECS::EntityHandle>& additionalEntities,
    ECS::ComponentTypeId typeId, Editor::EditorChangeNotifications* notifications)
{
    auto entities = additionalEntities;
    entities.push_back(primary);
    return Editor::MultiEntityUndo::MakeComponentSnapshotTarget(world, std::move(entities), typeId, notifications);
}

/// One undo step over TComponent on the primary entity and its peers that carry it.
template<typename TComponent>
inline Editor::UndoRedoService::SnapshotTarget MakeMultiComponentSnapshotTarget(
    ECS::World* world, ECS::EntityHandle primary, const std::vector<ECS::EntityHandle>& additionalEntities,
    Editor::EditorChangeNotifications* notifications)
{
    return MakeMultiComponentSnapshotTargetById(world, primary, additionalEntities,
                                                ECS::GetComponentTypeId<TComponent>(), notifications);
}

/// One-shot commit with undo support. Captures before state, applies the lambda,
/// writes to world, and pushes a SnapshotCommand. Falls back to CommitComponentUpdate
/// when undo is null.
template<typename TComponent, typename ApplyFn>
inline void CommitComponentWithUndo(ECS::World* w, ECS::EntityHandle e,
                                    Editor::EditorChangeNotifications* n,
                                    Editor::UndoRedoService* undo,
                                    const std::string& name, ApplyFn&& apply)
{
    auto* comp = w->GetComponent<TComponent>(e);
    if (!comp)
        return;

    TComponent updated = *comp;
    Scene::CopyStoredComponent(updated, comp);
    apply(updated);

    if (undo)
    {
        auto target = MakeComponentSnapshotTarget<TComponent>(w, e, n);
        auto edit = undo->BeginInteractiveEdit(name, std::move(target));
        w->AddComponentImmediate(e, updated);
        edit.Commit();
    }
    else
    {
        Editor::CommitComponentUpdate(w, e, n, updated);
    }
}

/// Applies `apply` to entity `e`'s TComponent and writes it back: in place when an undo edit
/// records the change, through CommitComponentUpdate (which notifies) when none does.
template<typename TComponent, typename ApplyFn>
inline void ApplyComponentEdit(ECS::World* w, ECS::EntityHandle e, Editor::EditorChangeNotifications* n,
                               bool recorded, ApplyFn& apply)
{
    const auto* comp = w->GetComponent<TComponent>(e);
    if (!comp)
        return;
    TComponent updated = *comp;
    Scene::CopyStoredComponent(updated, comp);
    apply(updated);
    if (recorded)
        w->AddComponentImmediate(e, updated);
    else
        Editor::CommitComponentUpdate(w, e, n, updated);
}

/// CommitComponentWithUndo for a selection: the same edit to `primary` and to every entity of
/// `additionalEntities` holding TComponent, recorded as one undo entry.
template<typename TComponent, typename ApplyFn>
inline void CommitComponentsWithUndo(ECS::World* w, ECS::EntityHandle primary,
                                     const std::vector<ECS::EntityHandle>& additionalEntities,
                                     Editor::EditorChangeNotifications* n, Editor::UndoRedoService* undo,
                                     const std::string& name, ApplyFn&& apply)
{
    std::optional<Editor::UndoRedoService::InteractiveEdit> edit;
    if (undo)
        edit.emplace(undo->BeginInteractiveEdit(
            name, MakeMultiComponentSnapshotTarget<TComponent>(w, primary, additionalEntities, n)));
    ApplyComponentEdit<TComponent>(w, primary, n, edit.has_value(), apply);
    for (ECS::EntityHandle e : additionalEntities)
        if (e != primary)
            ApplyComponentEdit<TComponent>(w, e, n, edit.has_value(), apply);
    if (edit)
        edit->Commit();
}

/// The cancel of a row's open interactive edit, for a field's `SetOnCancel`: the undo service puts back each entity's
/// state from before the first preview and records no step. Empty without an undo service; the field then announces
/// its start value through ValueChanged.
inline std::function<void()> MakeCancelEdit(
    const std::shared_ptr<std::optional<Editor::UndoRedoService::InteractiveEdit>>& editState,
    const Editor::UndoRedoService* undo)
{
    if (!undo)
        return {};
    return [editState]() {
        if (!editState->has_value())
            return;
        // Cancel notifies, which can rebuild the inspector and destroy this lambda: cancel a local.
        auto edit = std::move(editState->value());
        editState->reset();
        edit.Cancel();
    };
}

/// The callbacks of an interactive component edit (MakeComponentInteractiveHandlers). `Cancel` ends an open edit at
/// each entity's own value with no undo step and does nothing when no edit is open; it is empty without an undo
/// service.
template<typename V>
struct ComponentInteractiveHandlers
{
    std::function<void(V)> Preview;
    std::function<void(V)> Commit;
    std::function<void()> Cancel;
};

/// Gives `field` the cancel `cancel`, which runs `resync` first. `resync` shows the field's restored value in the
/// row's other controls. Nothing runs after `cancel`, because it can rebuild the inspector and destroy this callback.
/// Sets no cancel when `cancel` is empty; the field then announces its start value through ValueChanged.
template<typename Field>
inline void SetCancelAfterResync(Field* field, std::function<void()> cancel, std::function<void()> resync)
{
    if (!cancel)
        return;
    field->SetOnCancel([resync = std::move(resync), cancel = std::move(cancel)]() {
        resync();
        cancel();
    });
}

/// Gives a slider row's `slider` and number `box` the row's one cancel (SetCancelAfterResync). A cancelled drag
/// shows the slider's restored value in the box; a cancelled typed value puts the slider back at the box's value.
inline void SetSliderRowCancel(Slider* slider, FloatField* box, const std::function<void()>& cancel)
{
    SetCancelAfterResync(box, cancel, [slider, box]() { slider->SetValueWithoutNotify(box->GetValue()); });
    SetCancelAfterResync(slider, cancel, [slider, box]() { box->SetValueWithoutNotify(slider->GetValue()); });
}

/// Build the preview, commit and cancel callbacks that drive an interactive ECS-component edit
/// for a value-typed row. The first preview begins one interactive
/// undo edit and each subsequent preview/commit feeds it; a typed commit with no prior
/// preview records its own entry. Multi-selection mirrors the edit to `additionalEntities`.
/// Shared by component-backed Inspector fields and sliders so this multi-entity
/// undo lifecycle lives in exactly one place.
///
/// `applyPreview` is what an edit in flight writes and `applyCommit` what its commit
/// writes. Every preview and the commit start from the live component, which holds
/// the last preview, so a write that settles other fields from the component's own
/// state belongs to the commit alone: in a preview it would settle them again from
/// the last preview's result, and a value passed on the way would stick.
template<typename TComponent, typename V, typename PreviewFn, typename CommitFn>
inline ComponentInteractiveHandlers<V>
MakeComponentInteractiveHandlers(ECS::World* w, ECS::EntityHandle e,
                                 Editor::EditorChangeNotifications* n,
                                 Editor::UndoRedoService* undo,
                                 std::string name, PreviewFn applyPreview, CommitFn applyCommit,
                                 const std::vector<ECS::EntityHandle>& additionalEntities,
                                 std::function<ECS::World*()> getWorld = {})
{
    using OptEdit = std::optional<Editor::UndoRedoService::InteractiveEdit>;
    auto editPtr = std::make_shared<OptEdit>();
    auto extras = std::make_shared<std::vector<ECS::EntityHandle>>(additionalEntities);
    // Inspector controls may briefly outlive the world binding they were built
    // for. Reject callbacks after a rebind instead of touching expectedWorld.
    auto resolveWorld = [expectedWorld = w, getWorld = std::move(getWorld)]() -> ECS::World*
    {
        if (!getWorld)
            return expectedWorld;
        ECS::World* currentWorld = getWorld();
        return currentWorld == expectedWorld ? currentWorld : nullptr;
    };

    std::function<void(V)> preview =
        [resolveWorld, e, n, undo, name, apply = std::move(applyPreview), editPtr, extras](V v)
        {
            ECS::World* activeWorld = resolveWorld();
            if (!activeWorld)
            {
                // The widget was rebound while an interaction was active. The
                // snapshot target is bound to the edited world, so cancelling
                // here restores any preview instead of stranding it there.
                if (editPtr->has_value())
                {
                    editPtr->value().Cancel();
                    editPtr->reset();
                }
                return;
            }
            auto* comp = activeWorld->GetComponent<TComponent>(e);
            if (!comp)
                return;

            if ((!editPtr->has_value() || !editPtr->value()) && undo)
            {
                auto target = extras->empty()
                    ? MakeComponentSnapshotTarget<TComponent>(activeWorld, e, n)
                    : MakeMultiComponentSnapshotTarget<TComponent>(activeWorld, e, *extras, n);
                editPtr->emplace(undo->BeginInteractiveEdit(name, std::move(target)));
            }

            if (undo && (!editPtr->has_value() || !editPtr->value()))
                return;
            comp = activeWorld->GetComponent<TComponent>(e);
            if (!comp)
                return;
            TComponent updated = *comp;
            Scene::CopyStoredComponent(updated, comp);
            apply(updated, v);

            if (editPtr->has_value() && editPtr->value())
            {
                editPtr->value().Preview([activeWorld, e, &updated, extras, apply, v]{
                    activeWorld->AddComponentImmediate(e, updated);
                    for (const auto& extraEntity : *extras)
                    {
                        const auto* peerComponent = activeWorld->GetComponent<TComponent>(extraEntity);
                        if (!peerComponent) continue;
                        TComponent peerUpdated = *peerComponent;
                        Scene::CopyStoredComponent(peerUpdated, peerComponent);
                        apply(peerUpdated, v);
                        activeWorld->AddComponentImmediate(extraEntity, peerUpdated);
                    }
                });
                // InteractiveEdit::Preview dispatches SnapshotTarget::Notify for
                // the primary component and every additional entity.
            }
            else
            {
                Editor::PreviewComponentUpdate(activeWorld, e, n, updated);
                for (const auto& extraEntity : *extras)
                {
                    const auto* peerComponent = activeWorld->GetComponent<TComponent>(extraEntity);
                    if (!peerComponent) continue;
                    TComponent peerUpdated = *peerComponent;
                    Scene::CopyStoredComponent(peerUpdated, peerComponent);
                    apply(peerUpdated, v);
                    Editor::PreviewComponentUpdate(activeWorld, extraEntity, n, peerUpdated);
                }
            }
        };

    std::function<void(V)> commit =
        [resolveWorld, e, n, undo, name, apply = std::move(applyCommit), editPtr, extras](V v)
        {
            ECS::World* activeWorld = resolveWorld();
            if (!activeWorld)
            {
                if (editPtr->has_value())
                {
                    editPtr->value().Cancel();
                    editPtr->reset();
                }
                return;
            }
            auto* comp = activeWorld->GetComponent<TComponent>(e);
            if (!comp)
                return;

            TComponent updated = *comp;
            Scene::CopyStoredComponent(updated, comp);
            apply(updated, v);

            if (editPtr->has_value() && editPtr->value())
            {
                activeWorld->AddComponentImmediate(e, updated);
                for (const auto& extraEntity : *extras)
                {
                    const auto* peerComponent = activeWorld->GetComponent<TComponent>(extraEntity);
                    if (!peerComponent) continue;
                    TComponent peerUpdated = *peerComponent;
                    Scene::CopyStoredComponent(peerUpdated, peerComponent);
                    apply(peerUpdated, v);
                    activeWorld->AddComponentImmediate(extraEntity, peerUpdated);
                }
                editPtr->value().Commit();
                // InteractiveEdit::Commit dispatches SnapshotTarget::Notify.
                editPtr->reset();
            }
            else
            {
                // A typed value or label double-click can commit without a
                // preceding preview. Use the same snapshot target here so a
                // multi-selection reset remains one atomic undo operation.
                std::optional<Editor::UndoRedoService::InteractiveEdit> oneShot;
                if (undo)
                {
                    auto target = extras->empty()
                        ? MakeComponentSnapshotTarget<TComponent>(activeWorld, e, n)
                        : MakeMultiComponentSnapshotTarget<TComponent>(activeWorld, e, *extras, n);
                    oneShot.emplace(undo->BeginInteractiveEdit(name, std::move(target)));
                }

                if (undo && (!oneShot || !*oneShot))
                    return;
                activeWorld->AddComponentImmediate(e, updated);
                for (const auto& extraEntity : *extras)
                {
                    const auto* peerComponent = activeWorld->GetComponent<TComponent>(extraEntity);
                    if (!peerComponent) continue;
                    TComponent peerUpdated = *peerComponent;
                    Scene::CopyStoredComponent(peerUpdated, peerComponent);
                    apply(peerUpdated, v);
                    activeWorld->AddComponentImmediate(extraEntity, peerUpdated);
                }

                const bool committedWithUndo =
                    oneShot.has_value() && oneShot->operator bool();
                if (committedWithUndo)
                    oneShot->Commit();

                // A valid InteractiveEdit owns the notification. Preserve the
                // explicit fallback for callers without undo or when the initial
                // snapshot could not be captured.
                if (n && !committedWithUndo)
                {
                    n->NotifyComponentCommit<TComponent>(activeWorld, e);
                    for (auto& ex : *extras)
                        n->NotifyComponentCommit<TComponent>(activeWorld, ex);
                }
            }
        };

    return {std::move(preview), std::move(commit), MakeCancelEdit(editPtr, undo)};
}

/// The same for a row whose previews and commit write the same thing.
template<typename TComponent, typename V, typename ApplyFn>
inline ComponentInteractiveHandlers<V>
MakeComponentInteractiveHandlers(ECS::World* w, ECS::EntityHandle e,
                                 Editor::EditorChangeNotifications* n,
                                 Editor::UndoRedoService* undo,
                                 std::string name, ApplyFn apply,
                                 const std::vector<ECS::EntityHandle>& additionalEntities,
                                 std::function<ECS::World*()> getWorld = {})
{
    return MakeComponentInteractiveHandlers<TComponent, V, ApplyFn, ApplyFn>(
        w, e, n, undo, std::move(name), apply, apply, additionalEntities, std::move(getWorld));
}

/// Float row: preview (live drag / typing) + commit (mouse up) for an ECS component field.
template<typename TComponent, typename ApplyFn>
inline FloatField* AddComponentFloatRowWithDrag(UIElement* parent, const std::string& label, float initial,
                                                ECS::World* w, ECS::EntityHandle e,
                                                Editor::EditorChangeNotifications* n, ApplyFn&& apply,
                                                const char* tooltip = nullptr,
                                                const std::vector<ECS::EntityHandle>& additionalEntities = {},
                                                float minValue = -std::numeric_limits<float>::infinity(),
                                                float maxValue = std::numeric_limits<float>::infinity())
{
    auto extras = std::make_shared<std::vector<ECS::EntityHandle>>(additionalEntities);
    return AddFloatRowWithDrag(parent, label, initial,
        [w, e, n, apply, extras](float v)
        {
            auto* comp = w->GetComponent<TComponent>(e);
            if (!comp)
                return;
            TComponent updated = *comp;
            Scene::CopyStoredComponent(updated, comp);
            apply(updated, v);
            Editor::PreviewComponentUpdate(w, e, n, updated);
            for (const auto& extraEntity : *extras)
            {
                const auto* peerComponent = w->GetComponent<TComponent>(extraEntity);
                if (!peerComponent) continue;
                TComponent peerUpdated = *peerComponent;
                Scene::CopyStoredComponent(peerUpdated, peerComponent);
                apply(peerUpdated, v);
                Editor::PreviewComponentUpdate(w, extraEntity, n, peerUpdated);
            }
        },
        [w, e, n, apply, extras](float v)
        {
            auto* comp = w->GetComponent<TComponent>(e);
            if (!comp)
                return;
            TComponent updated = *comp;
            Scene::CopyStoredComponent(updated, comp);
            apply(updated, v);
            Editor::CommitComponentUpdate(w, e, n, updated);
            for (const auto& extraEntity : *extras)
            {
                const auto* peerComponent = w->GetComponent<TComponent>(extraEntity);
                if (!peerComponent) continue;
                TComponent peerUpdated = *peerComponent;
                Scene::CopyStoredComponent(peerUpdated, peerComponent);
                apply(peerUpdated, v);
                Editor::CommitComponentUpdate(w, extraEntity, n, peerUpdated);
            }
        },
        std::numeric_limits<float>::quiet_NaN(),
        tooltip,
        minValue,
        maxValue);
}

/// Float row with undo support. Drag gestures are tracked as a single interactive
/// edit (one undo entry per drag). Direct keyboard commits create their own entry.
/// Escape after typing or during a label drag puts back each entity's own value and records no entry.
template<typename TComponent, typename ApplyFn>
inline FloatField* AddComponentFloatRowWithDrag(UIElement* parent, const std::string& label, float initial,
                                                ECS::World* w, ECS::EntityHandle e,
                                                Editor::EditorChangeNotifications* n,
                                                Editor::UndoRedoService* undo,
                                                const std::string& name, ApplyFn&& apply,
                                                float defaultValue = 0.0f,
                                                const char* tooltip = nullptr,
                                                const std::vector<ECS::EntityHandle>& additionalEntities = {},
                                                float minValue = -std::numeric_limits<float>::infinity(),
                                                float maxValue = std::numeric_limits<float>::infinity())
{
    auto handlers = MakeComponentInteractiveHandlers<TComponent, float>(
        w, e, n, undo, name, std::forward<ApplyFn>(apply), additionalEntities);
    FloatField* field = AddFloatRowWithDrag(parent, label, initial,
        std::move(handlers.Preview), std::move(handlers.Commit),
        defaultValue, tooltip, minValue, maxValue);
    field->SetOnCancel(std::move(handlers.Cancel));
    return field;
}

/// A [0,1] multiplier presented the way an author reads it: the field shows a PERCENTAGE of
/// whatever the multiplier scales and the thumb sits at the multiplier itself.
/// `labelFor` returns the row's label for a stored value, so a caller can carry the absolute the
/// percentage lands on ("Height (0.36 m)"); it is re-evaluated on every change. The field always
/// reads a bare percentage with a "%" suffix, because a unit long enough to hold an absolute does
/// not fit beside the number.
/// `onEditPhase`, when set, hears the gesture: true before each drag step is previewed, false once
/// the value is committed (the end of a drag, or a typed value). A caller whose edit is expensive
/// downstream holds a signal across the drag with it.
template<typename TComponent, typename ApplyFn, typename LabelFn>
inline SliderWithFloatValueRow AddComponentMultiplierPercentRow(
    UIElement* parent, float initial,
    ECS::World* w, ECS::EntityHandle e,
    Editor::EditorChangeNotifications* n, ApplyFn&& apply, LabelFn&& labelFor,
    const char* tooltip,
    const std::vector<ECS::EntityHandle>& additionalEntities = {},
    std::function<void(bool previewing)> onEditPhase = {})
{
    auto extras = std::make_shared<std::vector<ECS::EntityHandle>>(additionalEntities);
    auto run = [w, e, n, apply, extras, onEditPhase](float value, bool commit)
    {
        if (onEditPhase && !commit)
            onEditPhase(true);
        auto applyTo = [w, n, &apply, value, commit](ECS::EntityHandle target)
        {
            const auto* comp = w->GetComponent<TComponent>(target);
            if (!comp)
                return;
            TComponent updated = *comp;
            Scene::CopyStoredComponent(updated, comp);
            apply(updated, value);
            if (commit)
                Editor::CommitComponentUpdate(w, target, n, updated);
            else
                Editor::PreviewComponentUpdate(w, target, n, updated);
        };
        applyTo(e);
        for (auto& ex : *extras)
            applyTo(ex);
        if (onEditPhase && commit)
            onEditPhase(false);
    };

    auto row = AddSliderWithFloatValueRow(parent, labelFor(initial), initial * 100.0f,
                                          0.0f, 100.0f, tooltip);
    Slider* slider = row.Slider;
    FloatField* field = row.ValueField;
    Label* rowLabel = row.Label;
    slider->SetMin(0.0f);
    slider->SetMax(1.0f);
    slider->SetValueWithoutNotify(initial);
    field->SetValue(initial * 100.0f);
    field->SetSuffix("%");
    field->SetSuffixAlignment(SuffixAlignment::AfterText);
    ApplySliderFloatValueFieldStyle(field, kInspectorPercentValueFieldWidthPx);

    auto show = [field, rowLabel, labelFor](float value)
    {
        field->SetValue(value * 100.0f);
        if (rowLabel)
            rowLabel->SetText(labelFor(value));
    };
    slider->SetOnValueChanging([run, show](const float& v)
    {
        show(v);
        run(v, false);
    });
    slider->SetOnValueChanged([run, show](const float& v)
    {
        show(v);
        run(v, true);
    });
    field->SetOnValueChanged([run, slider, rowLabel, labelFor](const float& percent)
    {
        const float v = Math::Clamp01(percent / 100.0f);
        slider->SetValueWithoutNotify(v);
        if (rowLabel)
            rowLabel->SetText(labelFor(v));
        run(v, true);
    });
    return row;
}

/// Bounded float slider row (visible track + thumb + value bubble): preview (live
/// drag) + commit (release) for an ECS component field with a known [min,max] range.
template<typename TComponent, typename ApplyFn>
inline Slider* AddComponentFloatSliderRow(UIElement* parent, const std::string& label, float initial,
                                          float minValue, float maxValue,
                                          ECS::World* w, ECS::EntityHandle e,
                                          Editor::EditorChangeNotifications* n, ApplyFn&& apply,
                                          const char* tooltip = nullptr,
                                          const std::vector<ECS::EntityHandle>& additionalEntities = {})
{
    auto extras = std::make_shared<std::vector<ECS::EntityHandle>>(additionalEntities);
    return AddFloatSliderRow(parent, label, initial, minValue, maxValue,
        [w, e, n, apply, extras](float v)
        {
            auto* comp = w->GetComponent<TComponent>(e);
            if (!comp)
                return;
            TComponent updated = *comp;
            Scene::CopyStoredComponent(updated, comp);
            apply(updated, v);
            Editor::PreviewComponentUpdate(w, e, n, updated);
            for (const auto& extraEntity : *extras)
            {
                const auto* peerComponent = w->GetComponent<TComponent>(extraEntity);
                if (!peerComponent) continue;
                TComponent peerUpdated = *peerComponent;
                Scene::CopyStoredComponent(peerUpdated, peerComponent);
                apply(peerUpdated, v);
                Editor::PreviewComponentUpdate(w, extraEntity, n, peerUpdated);
            }
        },
        [w, e, n, apply, extras](float v)
        {
            auto* comp = w->GetComponent<TComponent>(e);
            if (!comp)
                return;
            TComponent updated = *comp;
            Scene::CopyStoredComponent(updated, comp);
            apply(updated, v);
            Editor::CommitComponentUpdate(w, e, n, updated);
            for (const auto& extraEntity : *extras)
            {
                const auto* peerComponent = w->GetComponent<TComponent>(extraEntity);
                if (!peerComponent) continue;
                TComponent peerUpdated = *peerComponent;
                Scene::CopyStoredComponent(peerUpdated, peerComponent);
                apply(peerUpdated, v);
                Editor::CommitComponentUpdate(w, extraEntity, n, peerUpdated);
            }
        },
        tooltip).Slider;
}

/// Bounded float slider row with undo support. Live drag updates share one
/// interactive edit, so releasing the thumb records a single undo entry.
/// Programmatic/direct commits without a preceding preview also record one entry.
/// Escape during a drag or after typing in the number box keeps each entity's value and records no entry.
template<typename TComponent, typename ApplyFn>
inline Slider* AddComponentFloatSliderRow(UIElement* parent, const std::string& label, float initial,
                                          float minValue, float maxValue,
                                          ECS::World* w, ECS::EntityHandle e,
                                          Editor::EditorChangeNotifications* n,
                                          Editor::UndoRedoService* undo,
                                          const std::string& name, ApplyFn&& apply,
                                          const char* tooltip = nullptr,
                                          const std::vector<ECS::EntityHandle>& additionalEntities = {})
{
    auto handlers = MakeComponentInteractiveHandlers<TComponent, float>(
        w, e, n, undo, name, std::forward<ApplyFn>(apply), additionalEntities);
    const SliderWithFloatValueRow row = AddFloatSliderRow(parent, label, initial, minValue, maxValue,
        std::move(handlers.Preview), std::move(handlers.Commit), tooltip);
    SetSliderRowCancel(row.Slider, row.ValueField, handlers.Cancel);
    return row.Slider;
}

/// A slider row with a number box for the reflected length `fieldName` of TComponent. The slider spans the
/// field's range up to `sliderMaxMeters`; a typed value takes the whole range. A drag is one undo step over
/// the selection, and Escape during a drag or in the number box keeps each entity's value. The row shows the
/// field's override marks and menu (BindFieldRow). Returns the row, or null when the field has no range.
template <typename TComponent>
UIElement* AddReflectedLengthSliderRow(const InspectorContext& context, std::string_view fieldName,
                                       float TComponent::*member, const TComponent& shown,
                                       const std::string& undoPrefix,
                                       float sliderMaxMeters = std::numeric_limits<float>::infinity())
{
    if (!context.Parent || !context.World)
        return nullptr;
    const ECS::ComponentTypeId typeId = ECS::GetComponentTypeId<TComponent>();
    const ECS::FieldInfo* field = ECS::ComponentFieldRegistry::FindField(typeId, fieldName);
    if (!field || !field->HasRange)
        return nullptr;
    const std::string label = FieldDisplayName(*field);
    auto handlers = MakeComponentInteractiveHandlers<TComponent, float>(
        context.World, context.Entity, context.ChangeNotifications, context.Undo, undoPrefix + label,
        [member](TComponent& component, float meters) { component.*member = meters; },
        GetAdditionalEntities(context));
    std::function<void(float)> commit = handlers.Commit;
    const SliderWithFloatValueRow slider = AddFloatSliderRow(
        context.Parent, label, shown.*member, field->MinValue, std::min(field->MaxValue, sliderMaxMeters),
        std::move(handlers.Preview), std::move(handlers.Commit), ReflectedTooltip(typeId, fieldName));
    slider.ValueField->SetOnValueChanged(
        [track = slider.Slider, box = slider.ValueField, min = field->MinValue, max = field->MaxValue,
         commit](const float& typed)
        {
            const float meters = std::clamp(typed, min, max);
            track->SetValueWithoutNotify(meters);
            box->SetValueWithoutNotify(meters);
            commit(meters);
        });
    SetSliderRowCancel(slider.Slider, slider.ValueField, handlers.Cancel);
    UIElement* row = InspectorUI::RowOfControl(slider.Slider);
    BindFieldRow(context, typeId, row, std::string(fieldName));
    return row;
}

/// Int row: preview + commit for an ECS component field.
template<typename TComponent, typename ApplyFn>
inline IntField* AddComponentIntRowWithDrag(UIElement* parent, const std::string& label, int initial,
                                            ECS::World* w, ECS::EntityHandle e,
                                            Editor::EditorChangeNotifications* n, ApplyFn&& apply,
                                            const char* tooltip = nullptr,
                                            const std::vector<ECS::EntityHandle>& additionalEntities = {})
{
    auto extras = std::make_shared<std::vector<ECS::EntityHandle>>(additionalEntities);
    return AddIntRowWithDrag(parent, label, initial,
        [w, e, n, apply, extras](int v)
        {
            auto* comp = w->GetComponent<TComponent>(e);
            if (!comp)
                return;
            TComponent updated = *comp;
            Scene::CopyStoredComponent(updated, comp);
            apply(updated, v);
            Editor::PreviewComponentUpdate(w, e, n, updated);
            for (const auto& extraEntity : *extras)
            {
                const auto* peerComponent = w->GetComponent<TComponent>(extraEntity);
                if (!peerComponent) continue;
                TComponent peerUpdated = *peerComponent;
                Scene::CopyStoredComponent(peerUpdated, peerComponent);
                apply(peerUpdated, v);
                Editor::PreviewComponentUpdate(w, extraEntity, n, peerUpdated);
            }
        },
        [w, e, n, apply, extras](int v)
        {
            auto* comp = w->GetComponent<TComponent>(e);
            if (!comp)
                return;
            TComponent updated = *comp;
            Scene::CopyStoredComponent(updated, comp);
            apply(updated, v);
            Editor::CommitComponentUpdate(w, e, n, updated);
            for (const auto& extraEntity : *extras)
            {
                const auto* peerComponent = w->GetComponent<TComponent>(extraEntity);
                if (!peerComponent) continue;
                TComponent peerUpdated = *peerComponent;
                Scene::CopyStoredComponent(peerUpdated, peerComponent);
                apply(peerUpdated, v);
                Editor::CommitComponentUpdate(w, extraEntity, n, peerUpdated);
            }
        },
        std::numeric_limits<int>::min(),
        tooltip);
}

/// Int row with undo support. Same gesture-tracking and Escape approach as the float overload.
template<typename TComponent, typename ApplyFn>
inline IntField* AddComponentIntRowWithDrag(UIElement* parent, const std::string& label, int initial,
                                            ECS::World* w, ECS::EntityHandle e,
                                            Editor::EditorChangeNotifications* n,
                                            Editor::UndoRedoService* undo,
                                            const std::string& name, ApplyFn&& apply,
                                            int defaultValue = 0,
                                            const char* tooltip = nullptr,
                                            const std::vector<ECS::EntityHandle>& additionalEntities = {})
{
    auto handlers = MakeComponentInteractiveHandlers<TComponent, int>(
        w, e, n, undo, name, std::forward<ApplyFn>(apply), additionalEntities);
    IntField* field = AddIntRowWithDrag(parent, label, initial,
        std::move(handlers.Preview), std::move(handlers.Commit),
        defaultValue, tooltip);
    field->SetOnCancel(std::move(handlers.Cancel));
    return field;
}

} // namespace InspectorDrag
} // namespace GameEngine
