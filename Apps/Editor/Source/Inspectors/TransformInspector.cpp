#include "Inspectors/TransformInspector.h"

#include "InspectorRegistry.h"
#include "Platform/SystemMetrics.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "Inspectors/InspectorOverrideRows.h"

#include "EditorChangeNotifications.h"
#include "Editor/Entities/EditorComponentTraits.h"
#include "Editor/Entities/EntityDisplayName.h"
#include "Editor/Entities/EditorECSHelpers.h"
#include "UndoRedo/History/HistoryComponentTargets.h"
#include "UndoRedo/UndoRedoService.h"

#include "UI/EditorIcons.h"
#include "UI/Controls/InspectorNotice.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Vector3Field.h"
#include "UI/Controls/WorldPositionField.h"
#include "UI/InspectorSection.h"
#include "UI/Interaction/ContextMenuManipulator.h"
#include "UI/StyleProperties.h"

#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Transform.h"
#include "Mathematics/Matrix3x3.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Types/FormatNumber.h"
#include "Types/ParseNumber.h"
#include "Types/StringUtils.h"

#include "EditorContextMenu/UIContextMenu.h"
#include "Platform/Capabilities.h"
#include "Platform/ContextMenu.h"
#include "Platform/Clipboard.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <functional>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace GameEngine
{

using namespace Components;
using GameEngine::Mathematics::Quaternion;
using GameEngine::Mathematics::Vector3;

namespace
{

// Moves the live physics body of `entity` to the world position of its Transforms and its chain rotation.
void TeleportPhysicsBodyToWorldPose(ECS::World* world, ECS::EntityHandle entity)
{
    const Components::WorldTransform pose = Components::ComputeWorldPose(*world, entity);
    (void)Editor::TeleportPhysicsBody(world, entity, pose.GetPosition(),
                                      Components::ComputeChainRotation(*world, entity));
}

constexpr const char* kDrivenRowReason =
    "A component writes the Transform of a selected entity. The notice above says what to edit.";

// The notice of the first component of `entity` whose traits say that it writes the entity's Transform; empty for none.
std::string TransformDrivenNoticeOf(ECS::World& world, ECS::EntityHandle entity)
{
    const auto entries = Editor::EditorComponentTraitsRegistry::Get().Snapshot();
    for (const auto& [typeId, traits] : *entries)
    {
        if (!traits.TransformDrivenNotice || !world.HasComponent(entity, typeId))
            continue;
        if (std::string notice = traits.TransformDrivenNotice(world, entity); !notice.empty())
            return notice;
    }
    return {};
}

// The driven notice of a selection: the primary entity's, else that of the first other selected entity that a
// component drives, after the entity's name. An edit writes every selected entity, so one driven entity is enough.
std::string TransformDrivenNoticeOfSelection(ECS::World& world, ECS::EntityHandle primary,
                                             const std::vector<ECS::EntityHandle>& others)
{
    if (std::string notice = TransformDrivenNoticeOf(world, primary); !notice.empty())
        return notice;
    for (ECS::EntityHandle other : others)
    {
        if (!world.IsValid(other))
            continue;
        if (std::string notice = TransformDrivenNoticeOf(world, other); !notice.empty())
            return "Selected entity '" + Editor::EntityDisplayName(world, other) + "': " + notice;
    }
    return {};
}

using InspectorUI::ContainsFocusedElement;

class TransformInspectorSection final : public UIElement
{
public:
    explicit TransformInspectorSection(const InspectorContext& ctx)
        : m_World(ctx.World)
        , m_Entity(ctx.Entity)
        , m_Undo(ctx.Undo)
        , m_Changes(ctx.ChangeNotifications)
        , m_Window(ctx.Window)
    {
        // Store additional entities for multi-edit (skip the primary).
        for (const auto& e : ctx.Entities)
        {
            if (e != ctx.Entity && e.IsValid())
                m_AdditionalEntities.push_back(e);
        }

        AddClass("inspector-section");
        AddClass("inspector-section-transform");

        // A Transform that a system writes shows its notice over read-only rows.
        m_DrivenNotice = TransformDrivenNoticeOfSelection(*ctx.World, ctx.Entity, m_AdditionalEntities);
        if (EditorUI::InspectorNotice* notice =
                m_DrivenNotice.empty()
                    ? nullptr
                    : InspectorUI::AddNotice(this, m_DrivenNotice, EditorUI::InspectorNotice::Kind::Information))
            notice->SetId("transform-driven");
        BuildUI(ctx);
        if (!m_DrivenNotice.empty())
            DisableTrsRows();
        RefreshFromWorld();
        Subscribe();

        if (ctx.SimulationRefreshCallbacks)
        {
            // Simulation polling can observe a gizmo-written Transform before
            // its Preview notification reaches this section. Use the same
            // throttled refresh in both paths.
            ctx.SimulationRefreshCallbacks->push_back(
                [this]() { RefreshPreviewFromWorld(); });
        }

        if (ctx.Section)
        {
            ctx.Section->SetOnHeaderContextMenu([this](float x, float y) {
                ShowSectionContextMenu(x, y);
            });
        }
    }

    ~TransformInspectorSection() override
    {
        if (m_ActiveEdit)
        {
            m_ActiveEdit.Commit();
        }
        if (m_Changes && m_Sub)
        {
            m_Changes->Unsubscribe(m_Sub);
        }
    }

private:
    // The value callback of a three-axis row whose field is `TField`.
    template <typename TField>
    using RowCallback = std::function<void(const typename TField::ValueType&)>;

    // The transform values of one entity at the start of an edit.
    struct EntityTransformBaseline;

    // A row with a label and a three-axis field, which stacks under the label when its boxes cannot show their
    // values beside it (Vector3Row). `overrideField` is the Inspector field of the row, as
    // InspectorFieldForSceneKey names it: the reflected field ("Position") or the scene key ("rotation");
    // empty for a derived row, which has the row menu and no override marks.
    template <typename TField>
    void AddTrsVector3Row(const InspectorContext& context,
                          std::string overrideField,
                          const std::string& labelText,
                          const std::string& tooltip,
                          TField*& outField,
                          const std::type_identity_t<std::function<void(TField*)>>& configureField,
                          const RowCallback<TField>& onChanging,
                          const RowCallback<TField>& onChanged)
    {
        auto row = std::make_unique<Vector3Row>();
        row->AddClass("inspector-transform-trs-row");

        auto label = std::make_unique<Label>();
        Label* labelPtr = label.get();
        label->AddClass("inspector-field-label");
        label->SetText(labelText);
        label->SetTooltip(tooltip);

        auto field = std::make_unique<TField>();
        outField = field.get();
        field->AddClass("inspector-vector3");
        configureField(field.get());
        if (m_Undo)
            field->SetOnCancel([this]() { CancelActiveEdit(); });

        Vector3Row* rowPtr = row.get();
        row->AddChild(std::move(label));
        row->AddChild(std::move(field));
        rowPtr->Bind(labelPtr, outField, outField);
        AddChild(std::move(row));

        SetupLabelDrag(labelPtr, outField, onChanging, onChanged);
        std::vector<ContextMenuManipulator::Item> rowItems = RowMenuItems(outField, onChanged);
        if (overrideField.empty())
            rowPtr->AddManipulator(ContextMenuManipulator::Create(std::move(rowItems)));
        else
            BindFieldRow(context, ECS::GetComponentTypeId<Transform>(), rowPtr, std::move(overrideField),
                         std::move(rowItems));
    }

    void BuildUI(const InspectorContext& ctx)
    {
        AddTrsVector3Row(
            ctx, "Position",
            "Local Position",
            "Position relative to parent (or world origin if no parent)",
            m_LocalPos,
            [this](WorldPositionField* f) {
                f->ConfigureComponentIds("Transform.LocalPosition");
                f->SetDefaultValue(Mathematics::WorldPosition{});
                f->SetOnValueChanging([this](const Mathematics::WorldPosition& v) { OnLocalPositionChanging(v); });
                f->SetOnValueChanged([this](const Mathematics::WorldPosition& v) { OnLocalPositionChanged(v); });
            },
            [this](const Mathematics::WorldPosition& v) { OnLocalPositionChanging(v); },
            [this](const Mathematics::WorldPosition& v) { OnLocalPositionChanged(v); });

        AddTrsVector3Row(
            ctx, "rotation",
            "Local Rotation",
            "Rotation relative to parent in Euler angles (degrees, XYZ order)",
            m_LocalRot,
            [this](Vector3Field* f) {
                f->ConfigureComponentIds("Transform.LocalRotation");
                f->SetDefaultValue(Rendering::Vector3(0.0f, 0.0f, 0.0f));
                f->SetOnValueChanging([this](const Rendering::Vector3& v) { OnLocalRotationChanging(v); });
                f->SetOnValueChanged([this](const Rendering::Vector3& v) { OnLocalRotationChanged(v); });
            },
            [this](const Rendering::Vector3& v) { OnLocalRotationChanging(v); },
            [this](const Rendering::Vector3& v) { OnLocalRotationChanged(v); });

        AddTrsVector3Row(
            ctx, "scale",
            "Local Scale",
            "Scale relative to parent (1, 1, 1 = no scaling)",
            m_LocalScale,
            [this](Vector3Field* f) {
                f->ConfigureComponentIds("Transform.LocalScale");
                f->SetDefaultValue(Rendering::Vector3(1.0f, 1.0f, 1.0f));
                f->SetOnValueChanging([this](const Rendering::Vector3& v) { OnLocalScaleChanging(v); });
                f->SetOnValueChanged([this](const Rendering::Vector3& v) { OnLocalScaleChanged(v); });
            },
            [this](const Rendering::Vector3& v) { OnLocalScaleChanging(v); },
            [this](const Rendering::Vector3& v) { OnLocalScaleChanged(v); });

        AddTrsVector3Row(
            ctx, {},
            "World Position",
            "World-space position (derived from hierarchy); editing converts back to local space",
            m_WorldPos,
            [this](WorldPositionField* f) {
                f->ConfigureComponentIds("Transform.WorldPosition");
                f->SetDefaultValue(Mathematics::WorldPosition{});
                f->SetOnValueChanging([this](const Mathematics::WorldPosition& v) { OnWorldPositionChanging(v); });
                f->SetOnValueChanged([this](const Mathematics::WorldPosition& v) { OnWorldPositionChanged(v); });
            },
            [this](const Mathematics::WorldPosition& v) { OnWorldPositionChanging(v); },
            [this](const Mathematics::WorldPosition& v) { OnWorldPositionChanged(v); });
    }

    void DisableTrsRows()
    {
        for (const auto& child : GetChildren())
        {
            if (child->HasClass("inspector-transform-trs-row"))
                InspectorUI::DisableRow(child.get(), kDrivenRowReason);
        }
    }

    void Subscribe()
    {
        if (!m_Changes || !m_World || !m_Entity.IsValid())
        {
            return;
        }

        const ECS::ComponentTypeId transformType = ECS::GetComponentTypeId<Transform>();
        m_Sub = m_Changes->SubscribeComponentChanged(
            [this](const Editor::EditorChangeNotifications::ComponentChangedEvent& e)
            {
                if (e.world != m_World)
                {
                    return;
                }
                if (e.entity != m_Entity)
                {
                    return;
                }
                if (e.componentType != transformType)
                {
                    return;
                }

                // Keep numeric values live at 30 Hz without tying text updates
                // to an uncapped viewport. SetValue detects the fixed-size text
                // boxes and skips layout automatically.
                if (e.kind == Editor::EditorChangeNotifications::ChangeKind::Preview)
                {
                    RefreshPreviewFromWorld();
                    return;
                }

                m_LastPreviewRefresh = {};
                RefreshFromWorld();
            });
    }

    void RefreshPreviewFromWorld()
    {
        using clock = std::chrono::steady_clock;
        const auto now = clock::now();
        constexpr auto kPreviewInterval = std::chrono::milliseconds(33);
        if (m_LastPreviewRefresh.time_since_epoch().count() != 0 &&
            now - m_LastPreviewRefresh < kPreviewInterval)
        {
            return;
        }

        m_LastPreviewRefresh = now;
        RefreshFromWorld();
    }

    // Shows the primary entity's values. The row that holds the focus keeps its text.
    void RefreshFromWorld()
    {
        UIManager* ui = GetOwnerManager();
        static const std::string kEmpty;
        WriteRowsFromWorld(ui ? ui->GetFocusedElementId() : kEmpty);
    }

    // Shows the primary entity's values in each row that changed since it last showed them, except the row that
    // holds the element `focusId`. An empty id writes the focused row too.
    void WriteRowsFromWorld(const std::string& focusId)
    {
        if (!m_World || !m_Entity.IsValid() || !m_World->IsValid(m_Entity))
        {
            return;
        }

        auto* t = m_World->GetComponent<Transform>(m_Entity);
        if (!t)
        {
            return;
        }

        const Mathematics::WorldPosition localPos = t->GetPosition();
        Quaternion localRot = t->GetRotation();
        Vector3 localScale = t->GetScale();

        const Mathematics::WorldPosition worldPos = Components::ComputeWorldPose(*m_World, m_Entity).GetPosition();

        float32 xDeg = 0.0f, yDeg = 0.0f, zDeg = 0.0f;
        EulerXYZDegreesFromQuaternion(localRot, xDeg, yDeg, zDeg);

        auto vecChanged = [](const Rendering::Vector3& a, const Rendering::Vector3& b) -> bool
        {
            constexpr float eps = 1.0e-4f;
            return (std::fabs(a.x - b.x) > eps) || (std::fabs(a.y - b.y) > eps) || (std::fabs(a.z - b.z) > eps);
        };

        const Rendering::Vector3 localRotV(xDeg, yDeg, zDeg);
        const Rendering::Vector3 localScaleV(localScale.x, localScale.y, localScale.z);

        if (m_LocalPos && !ContainsFocusedElement(m_LocalPos, focusId) &&
            (!m_HasLastLocalPos || localPos != m_LastLocalPos))
        {
            m_LocalPos->SetValue(localPos);
            m_LastLocalPos = localPos;
            m_HasLastLocalPos = true;
        }
        if (m_LocalRot && !ContainsFocusedElement(m_LocalRot, focusId) &&
            (!m_HasLastLocalRot || vecChanged(localRotV, m_LastLocalRot)))
        {
            m_LocalRot->SetValue(localRotV);
            m_LastLocalRot = localRotV;
            m_HasLastLocalRot = true;
        }
        if (m_LocalScale && !ContainsFocusedElement(m_LocalScale, focusId) &&
            (!m_HasLastLocalScale || vecChanged(localScaleV, m_LastLocalScale)))
        {
            m_LocalScale->SetValue(localScaleV);
            m_LastLocalScale = localScaleV;
            m_HasLastLocalScale = true;
            m_LocalScaleLinkedLastValue = localScaleV;
            m_HasLocalScaleLinkedLastValue = true;
        }
        if (m_WorldPos && !ContainsFocusedElement(m_WorldPos, focusId) &&
            (!m_HasLastWorldPos || worldPos != m_LastWorldPos))
        {
            m_WorldPos->SetValue(worldPos);
            m_LastWorldPos = worldPos;
            m_HasLastWorldPos = true;
        }
    }

    // Every entity a transform edit can touch: the primary plus the rest of the
    // selection, minus any that lost validity or their Transform since selection.
    // Snapshotting the whole set is what makes a multi-entity edit undo in one step.
    std::vector<ECS::EntityHandle> CollectEditTargets() const
    {
        std::vector<ECS::EntityHandle> targets;
        if (!m_World)
            return targets;

        targets.reserve(m_AdditionalEntities.size() + 1u);
        auto addIfEditable = [this, &targets](ECS::EntityHandle entity)
        {
            if (!entity.IsValid() || !m_World->IsValid(entity))
                return;
            if (!m_World->GetComponent<Transform>(entity))
                return;
            targets.push_back(entity);
        };

        addIfEditable(m_Entity);
        for (const auto& ent : m_AdditionalEntities)
            addIfEditable(ent);
        return targets;
    }

    void EnsureEditStarted(const char* name)
    {
        if (m_ActiveEdit && m_ActiveEditName != name)
        {
            m_ActiveEdit.Commit();
            m_ActiveEdit = {};
        }
        if (m_ActiveEdit || !m_Undo || !m_World || !m_Entity.IsValid())
        {
            return;
        }

        std::vector<ECS::EntityHandle> targets = CollectEditTargets();
        if (targets.empty())
        {
            return;
        }

        const char* label = (name && *name) ? name : "Transform";
        m_ActiveEditName = label;
        // The start values belong to the undo step: the first preview of the step captures them again.
        ClearMultiEditBaseline();
        m_ActiveEdit = m_Undo->BeginInteractiveEdit(
            label,
            Editor::MultiEntityUndo::MakeComponentSnapshotTarget(
                m_World,
                std::move(targets),
                ECS::GetComponentTypeId<Transform>(),
                m_Changes));
    }

    template<typename ApplyFn>
    void PreviewEdit(const char* name, ApplyFn&& applyFn)
    {
        if (!m_World || !m_Entity.IsValid())
        {
            return;
        }

        if (m_Undo)
        {
            EnsureEditStarted(name);
            if (m_ActiveEdit)
            {
                m_ActiveEdit.Preview(std::forward<ApplyFn>(applyFn));
                return;
            }
            return;
        }

        // Fallback (no undo service): still apply and emit preview notifications.
        applyFn();
        if (m_Changes)
        {
            m_Changes->NotifyComponentChange<Transform>(m_World, m_Entity, Editor::EditorChangeNotifications::ChangeKind::Preview);
            for (const auto& ent : m_AdditionalEntities)
                m_Changes->NotifyComponentChange<Transform>(m_World, ent, Editor::EditorChangeNotifications::ChangeKind::Preview);
        }
    }

    // Ends an in-flight drag/scrub interactive edit (preview already applied to the world).
    // Discrete actions such as clipboard paste must not merge into that snapshot or undo
    // would revert past the pre-paste state in one step.
    void FinalizeActiveInteractiveEditIfAny()
    {
        if (!m_Undo || !m_ActiveEdit)
        {
            ClearMultiEditBaseline();
            return;
        }
        m_ActiveEdit.Commit();
        m_ActiveEdit = {};
        ClearMultiEditBaseline();
    }

    // Escape in a row or a cancelled label drag: the undo service puts back the bytes of each edited entity from
    // before the first preview and records no step. Every row then shows the restored values, the focused row too.
    void CancelActiveEdit()
    {
        m_ActiveEdit.Cancel();
        ClearMultiEditBaseline();
        InvalidateFieldValueCache();
        WriteRowsFromWorld({});
    }

    template<typename ApplyFn>
    void CommitEdit(const char* name, ApplyFn&& applyFn)
    {
        if (!m_World || !m_Entity.IsValid())
        {
            return;
        }

        if (m_Undo)
        {
            EnsureEditStarted(name);
            if (m_ActiveEdit)
            {
                // Ensure final state is applied (commit assumes world already reflects final).
                m_ActiveEdit.Preview(std::forward<ApplyFn>(applyFn));
                m_ActiveEdit.Commit();
                m_ActiveEdit = {};
                ClearMultiEditBaseline();
                return;
            }
            return;
        }

        // Fallback (no undo service): apply and emit commit notifications.
        applyFn();
        ClearMultiEditBaseline();
        if (m_Changes)
        {
            m_Changes->NotifyComponentCommit<Transform>(m_World, m_Entity);
            for (const auto& ent : m_AdditionalEntities)
                m_Changes->NotifyComponentCommit<Transform>(m_World, ent);
        }
    }

    // A position edit writes only the position, so the basis keeps a shear or a mirror that it holds.
    void ApplyLocalPositionToEntity(ECS::EntityHandle entity, const Mathematics::WorldPosition& position)
    {
        ECS::Entity entityView(m_World, entity);
        if (!entityView.IsValid())
            return;

        if (const Transform* transform = entityView.Get<Transform>())
        {
            Transform updated = *transform;
            updated.Position = position;
            m_World->AddComponentImmediate(entity, updated);
            TeleportPhysicsBodyToWorldPose(m_World, entity);
        }
    }

    void ApplyLocalPosition(const Mathematics::WorldPosition& v)
    {
        EnsureMultiEditBaseline();
        ApplyLocalPositionToEntity(m_Entity, v);
        for (const auto& ent : m_AdditionalEntities)
        {
            if (const EntityTransformBaseline* base = FindMultiEditBaseline(ent))
                ApplyLocalPositionToEntity(ent, Editor::MoveWithPrimary(base->localPos, m_MultiEditBaseline.primary.localPos, v));
        }
    }

    // A rotation edit composes the typed rotation with the scale at the start of the edit. FromTRS gives a rotation
    // times a positive scale, so a shear or a mirror in the start basis is lost.
    void ApplyLocalRotationToEntity(const EntityTransformBaseline& start, const Rendering::Vector3& rotationDegrees)
    {
        ECS::Entity entityView(m_World, start.entity);
        if (!entityView.IsValid())
            return;

        if (const Transform* transform = entityView.Get<Transform>())
        {
            Quaternion rotation = QuaternionFromEulerXYZDegrees(rotationDegrees.x, rotationDegrees.y, rotationDegrees.z);
            Transform updated = Transform::FromTRS(transform->GetPosition(), rotation, start.localScale);
            m_World->AddComponentImmediate(start.entity, updated);
            TeleportPhysicsBodyToWorldPose(m_World, start.entity);
        }
    }

    void ApplyLocalRotationEulerDegrees(const Rendering::Vector3& rotationDegrees)
    {
        EnsureMultiEditBaseline();
        const Quaternion primaryTarget = QuaternionFromEulerXYZDegrees(rotationDegrees.x, rotationDegrees.y, rotationDegrees.z);
        const Quaternion delta = (primaryTarget * m_MultiEditBaseline.primary.localRot.Conjugated()).Normalized();
        ApplyLocalRotationToEntity(m_MultiEditBaseline.primary, rotationDegrees);
        for (const auto& ent : m_AdditionalEntities)
        {
            if (const EntityTransformBaseline* base = FindMultiEditBaseline(ent))
            {
                const Quaternion rotation = (delta * base->localRot).Normalized();
                float32 xDegrees = 0.0f, yDegrees = 0.0f, zDegrees = 0.0f;
                EulerXYZDegreesFromQuaternion(rotation, xDegrees, yDegrees, zDegrees);
                ApplyLocalRotationToEntity(*base, Rendering::Vector3(xDegrees, yDegrees, zDegrees));
            }
        }
    }

    // A scale edit scales each column of the start basis to the typed scale (Editor::BasisWithScale), so a shear or a
    // mirror stays.
    void ApplyLocalScaleToEntity(const EntityTransformBaseline& start, const Rendering::Vector3& scale)
    {
        ECS::Entity entityView(m_World, start.entity);
        if (!entityView.IsValid())
            return;

        if (const Transform* transform = entityView.Get<Transform>())
        {
            Transform updated = *transform;
            updated.Basis = Editor::BasisWithScale(start.localBasis, Vector3(scale.x, scale.y, scale.z));
            m_World->AddComponentImmediate(start.entity, updated);
        }
    }

    void ApplyLocalScale(const Rendering::Vector3& scale)
    {
        EnsureMultiEditBaseline();
        const Vector3 primaryTarget(scale.x, scale.y, scale.z);
        const Vector3 primaryBase = m_MultiEditBaseline.primary.localScale;
        const Vector3 ratio(
            (primaryBase.x != 0.0f) ? (primaryTarget.x / primaryBase.x) : 1.0f,
            (primaryBase.y != 0.0f) ? (primaryTarget.y / primaryBase.y) : 1.0f,
            (primaryBase.z != 0.0f) ? (primaryTarget.z / primaryBase.z) : 1.0f);
        ApplyLocalScaleToEntity(m_MultiEditBaseline.primary, scale);
        for (const auto& ent : m_AdditionalEntities)
        {
            if (const EntityTransformBaseline* base = FindMultiEditBaseline(ent))
            {
                const Vector3 targetScale(
                    base->localScale.x * ratio.x,
                    base->localScale.y * ratio.y,
                    base->localScale.z * ratio.z);
                ApplyLocalScaleToEntity(*base, Rendering::Vector3(targetScale.x, targetScale.y, targetScale.z));
            }
        }
    }

    // Like the local position edit, it writes only the position.
    void ApplyWorldPositionToEntity(ECS::EntityHandle entity, const Mathematics::WorldPosition& position)
    {
        ECS::Entity entityView(m_World, entity);
        if (!entityView.IsValid())
            return;

        if (const Transform* transform = entityView.Get<Transform>())
        {
            const Components::WorldTransform parentPose = ComputeParentWorldPose(*m_World, entity);
            Transform updated = *transform;
            updated.Position = Components::LocalPositionUnder(parentPose, position);
            m_World->AddComponentImmediate(entity, updated);
            TeleportPhysicsBodyToWorldPose(m_World, entity);
        }
    }

    void ApplyWorldPosition(const Mathematics::WorldPosition& v)
    {
        EnsureMultiEditBaseline();
        ApplyWorldPositionToEntity(m_Entity, v);
        for (const auto& ent : m_AdditionalEntities)
        {
            if (const EntityTransformBaseline* base = FindMultiEditBaseline(ent))
                ApplyWorldPositionToEntity(ent, Editor::MoveWithPrimary(base->worldPos, m_MultiEditBaseline.primary.worldPos, v));
        }
    }

    void OnLocalPositionChanging(const Mathematics::WorldPosition& v)
    {
        PreviewEdit("Transform Position", [this, v]() { ApplyLocalPosition(v); });
    }
    void OnLocalPositionChanged(const Mathematics::WorldPosition& v)
    {
        CommitEdit("Transform Position", [this, v]() { ApplyLocalPosition(v); });
    }

    void OnLocalRotationChanging(const Rendering::Vector3& v)
    {
        PreviewEdit("Transform Rotation", [this, v]() { ApplyLocalRotationEulerDegrees(v); });
    }
    void OnLocalRotationChanged(const Rendering::Vector3& v)
    {
        CommitEdit("Transform Rotation", [this, v]() { ApplyLocalRotationEulerDegrees(v); });
    }

    void OnLocalScaleChanging(const Rendering::Vector3& v)
    {
        Rendering::Vector3 value = ResolveLinkedLocalScaleValue(v);
        if (m_LocalScaleLinked && m_LocalScale)
        {
            m_LocalScale->SetValue(value);
        }
        PreviewEdit("Transform Scale", [this, value]() { ApplyLocalScale(value); });
        RememberLinkedLocalScaleValue(value);
    }
    void OnLocalScaleChanged(const Rendering::Vector3& v)
    {
        Rendering::Vector3 value = ResolveLinkedLocalScaleValue(v);
        if (m_LocalScaleLinked && m_LocalScale)
        {
            m_LocalScale->SetValue(value);
        }
        CommitEdit("Transform Scale", [this, value]() { ApplyLocalScale(value); });
        RememberLinkedLocalScaleValue(value);
    }

    Rendering::Vector3 GetCurrentLocalScaleValue() const
    {
        if (m_LocalScale)
        {
            return m_LocalScale->GetValue();
        }

        if (m_World && m_Entity.IsValid() && m_World->IsValid(m_Entity))
        {
            if (auto* t = m_World->GetComponent<Transform>(m_Entity))
            {
                Vector3 s = t->GetScale();
                return Rendering::Vector3(s.x, s.y, s.z);
            }
        }

        return Rendering::Vector3(1.0f, 1.0f, 1.0f);
    }

    Rendering::Vector3 ResolveLinkedLocalScaleValue(const Rendering::Vector3& v)
    {
        if (!m_LocalScaleLinked)
        {
            return v;
        }

        const Rendering::Vector3 previous = m_HasLocalScaleLinkedLastValue
            ? m_LocalScaleLinkedLastValue
            : GetCurrentLocalScaleValue();

        const float dx = std::fabs(v.x - previous.x);
        const float dy = std::fabs(v.y - previous.y);
        const float dz = std::fabs(v.z - previous.z);

        float linkedValue = v.x;
        if (dy >= dx && dy >= dz)
        {
            linkedValue = v.y;
        }
        else if (dz >= dx && dz >= dy)
        {
            linkedValue = v.z;
        }

        return Rendering::Vector3(linkedValue, linkedValue, linkedValue);
    }

    void RememberLinkedLocalScaleValue(const Rendering::Vector3& v)
    {
        if (!m_LocalScaleLinked)
        {
            return;
        }

        m_LocalScaleLinkedLastValue = v;
        m_HasLocalScaleLinkedLastValue = true;
    }

    void OnWorldPositionChanging(const Mathematics::WorldPosition& v)
    {
        PreviewEdit("Transform World Position", [this, v]() { ApplyWorldPosition(v); });
    }
    void OnWorldPositionChanged(const Mathematics::WorldPosition& v)
    {
        CommitEdit("Transform World Position", [this, v]() { ApplyWorldPosition(v); });
    }

    // Helper to set up drag-to-adjust on a label for a three-axis row field
    // Double-click on label (without dragging) resets the row to its default value
    template <typename TField>
    void SetupLabelDrag(Label* label, TField* field, RowCallback<TField> onChanging, RowCallback<TField> onChanged)
    {
        if (!label || !field)
            return;

        {
            label->Style().Set(Style::Cursor, CursorStyle::ColResize);
        }

        // Double-click detected on MouseDown (second press) so we don't rely on MouseUp
        auto lastMouseDownTime = std::make_shared<std::chrono::steady_clock::time_point>();
        auto dragDidMove = std::make_shared<bool>(false);
        auto dragStart = std::make_shared<typename TField::ValueType>();

        label->RegisterEventHandler(kEventMouseDown, [this, label, field, lastMouseDownTime, dragDidMove, dragStart](UIEvent& e) {
            if (e.Button == 0) {
                auto now = std::chrono::steady_clock::now();
                if ((now - *lastMouseDownTime) < GameEngine::Platform::GetDoubleClickInterval()) {
                    // Second click completes a double-click: reset all three, don't start a drag
                    ResetRowToDefault(field);
                    *lastMouseDownTime = std::chrono::steady_clock::time_point{};
                    e.Stop();
                    return;
                }
                *lastMouseDownTime = now;
                *dragDidMove = false;
                m_DraggingLabel = label;
                m_DraggingRowField = field;
                m_DragStartX = e.X;
                *dragStart = field->GetValue();
                e.Capture(label);
                e.Stop();
            }
        });

        label->RegisterEventHandler(kEventMouseMove, [this, label, field, onChanging, dragDidMove, dragStart](UIEvent& e) {
            if (m_DraggingLabel && m_DraggingRowField == field) {
                float deltaX = e.X - m_DragStartX;
                if (!InspectorDrag::BeginLabelDragPastThreshold(label, *dragDidMove, deltaX))
                {
                    e.Stop();
                    return;
                }
                const float32 step = deltaX * InspectorDrag::kInspectorDragFloatSensitivity;
                const typename TField::ValueType newValue = *dragStart + Vector3(step, step, step);
                field->SetValue(newValue);
                if (onChanging) onChanging(newValue);
                e.Stop();
            }
        });

        label->RegisterEventHandler(kEventMouseUp, [this, field, onChanged, dragDidMove](UIEvent& e) {
            if (m_DraggingLabel && m_DraggingRowField == field && e.Button == 0) {
                m_DraggingLabel = nullptr;
                m_DraggingRowField = nullptr;
                if (*dragDidMove)
                {
                    if (onChanged) onChanged(field->GetValue());
                }
                e.Stop();
            }
        });

        label->RegisterEventHandler(kEventMouseCancel, [this, field, onChanged, dragDidMove, dragStart](UIEvent& e)
                                    { CancelLabelDrag(e, field, *dragDidMove, *dragStart, onChanged); });
    }

    // Escape or another button during a row label drag: a drag that moved the row puts back each entity's
    // transform. Without an undo service, the row takes its start values and onChanged commits them.
    template <typename TField>
    void CancelLabelDrag(UIEvent& e, TField* field, bool dragDidMove, const typename TField::ValueType& dragStart,
                         const RowCallback<TField>& onChanged)
    {
        if (!m_DraggingLabel || m_DraggingRowField != field)
            return;
        m_DraggingLabel = nullptr;
        m_DraggingRowField = nullptr;
        if (dragDidMove && m_Undo)
        {
            CancelActiveEdit();
        }
        else if (dragDidMove)
        {
            field->SetValue(dragStart);
            if (onChanged)
                onChanged(dragStart);
        }
        e.Stop();
    }

    const char* TransformVectorRowLabelForMenu(const UIElement* field) const
    {
        if (field == m_LocalPos)
            return "Local Position";
        if (field == m_LocalRot)
            return "Local Rotation";
        if (field == m_LocalScale)
            return "Local Scale";
        if (field == m_WorldPos)
            return "World Position";
        return "Transform";
    }

    // Drops the "value unchanged since last refresh" guards so the next refresh
    // repaints every row, including ones an edit changed indirectly (local ->
    // world position).
    void InvalidateFieldValueCache()
    {
        m_HasLastLocalPos = false;
        m_HasLastLocalRot = false;
        m_HasLastLocalScale = false;
        m_HasLastWorldPos = false;
    }

    // Reset is absolute for every selected entity: each lands on the row default.
    // Value edits instead offset the rest of the selection by the primary's delta,
    // which would leave a multi-selection scattered around the default.
    void ApplyRowValueToSelection(WorldPositionField* field, const Mathematics::WorldPosition& v)
    {
        auto applyOne = [this, field, &v](ECS::EntityHandle entity)
        {
            if (field == m_LocalPos)
                ApplyLocalPositionToEntity(entity, v);
            else if (field == m_WorldPos)
                ApplyWorldPositionToEntity(entity, v);
        };

        applyOne(m_Entity);
        for (const auto& ent : m_AdditionalEntities)
            applyOne(ent);
    }

    void ApplyRowValueToSelection(Vector3Field* field, const Rendering::Vector3& value)
    {
        EnsureMultiEditBaseline();
        ApplyRowValueToEntity(field, m_MultiEditBaseline.primary, value);
        for (const EntityTransformBaseline& start : m_MultiEditBaseline.additional)
            ApplyRowValueToEntity(field, start, value);
    }

    void ApplyRowValueToEntity(Vector3Field* field, const EntityTransformBaseline& start, const Rendering::Vector3& value)
    {
        if (field == m_LocalRot)
            ApplyLocalRotationToEntity(start, value);
        else if (field == m_LocalScale)
            ApplyLocalScaleToEntity(start, value);
    }

    template <typename TField>
    void ResetRowToDefault(TField* field)
    {
        if (!field || !m_World || !m_Entity.IsValid() || !m_World->IsValid(m_Entity))
            return;

        const typename TField::ValueType def = field->GetDefaultValue();
        const std::string undoName = std::string("Reset ") + TransformVectorRowLabelForMenu(field);

        FinalizeActiveInteractiveEditIfAny();
        CommitEdit(undoName.c_str(), [this, field, def]() { ApplyRowValueToSelection(field, def); });

        if constexpr (std::is_same_v<TField, Vector3Field>)
        {
            if (field == m_LocalScale)
                RememberLinkedLocalScaleValue(def);
        }

        InvalidateFieldValueCache();
        field->SetValue(def);
        RefreshFromWorld();
    }

    void ResetAllTransformValues()
    {
        if (!m_World || !m_Entity.IsValid() || !m_World->IsValid(m_Entity))
            return;
        if (!m_LocalPos || !m_LocalRot || !m_LocalScale)
            return;

        const Mathematics::WorldPosition pos = m_LocalPos->GetDefaultValue();
        const Rendering::Vector3 rot = m_LocalRot->GetDefaultValue();
        const Rendering::Vector3 scale = m_LocalScale->GetDefaultValue();

        FinalizeActiveInteractiveEditIfAny();
        CommitEdit("Reset Transform", [this, pos, rot, scale]() {
            ApplyAllTRSToEntity(m_Entity, pos, rot, scale);
            for (const auto& ent : m_AdditionalEntities)
                ApplyAllTRSToEntity(ent, pos, rot, scale);
        });

        RememberLinkedLocalScaleValue(scale);

        InvalidateFieldValueCache();
        m_LocalPos->SetValue(pos);
        m_LocalRot->SetValue(rot);
        m_LocalScale->SetValue(scale);
        RefreshFromWorld();
    }

    // The row's own menu entries: Copy, Paste and Reset of the whole row (X, Y, Z), and on Local Scale the
    // linked-scale toggle. Avoid '/' in labels: the menu splits paths on '/' into submenus.
    template <typename TField>
    std::vector<ContextMenuManipulator::Item> RowMenuItems(TField* field, const RowCallback<TField>& onChanged)
    {
        const std::string rowName = TransformVectorRowLabelForMenu(field);
        std::vector<ContextMenuManipulator::Item> items = {
            {.Path = "Copy " + rowName + " (X, Y, Z)",
             .IconPath = EditorIcons::kCopy,
             .OnActivate = [field]() { CopyRow(*field); }},
            {.Path = "Paste " + rowName + " (X, Y, Z)",
             .IconPath = EditorIcons::kPaste,
             .OnActivate = [this, field, onChanged]() { PasteRow(*field, onChanged); },
             .State = &RowPasteState<TField>},
            {.Separator = true},
            {.Path = "Reset " + rowName + " (X, Y, Z)",
             .IconPath = EditorIcons::kReset,
             .OnActivate = [this, field]() { ResetRowToDefault(field); }},
        };
        if (static_cast<UIElement*>(field) != m_LocalScale)
            return items;
        items.push_back({.Separator = true});
        items.push_back({.Path = "Linked Scale Values",
                         .IconPath = EditorIcons::kLink,
                         .OnActivate = [this]() { ToggleLinkedScale(); },
                         .State = [this]() { return ContextMenuManipulator::ItemState{.Checked = m_LocalScaleLinked}; }});
        return items;
    }

    // Paste is enabled while the clipboard holds three numbers that the row's value can hold. A read that can prompt
    // the user (web) is not made to peek: Paste stays enabled, and its own read does nothing on text that does not parse.
    template <typename TField>
    static ContextMenuManipulator::ItemState RowPasteState()
    {
        if (Platform::ClipboardReadCanPromptUser())
            return {};
        typename TField::ValueType parsed{};
        return {.Enabled = TryParseTransformRowClipboardText(Platform::GetClipboardText(), parsed)};
    }

    template <typename TField>
    static void CopyRow(const TField& field)
    {
        Platform::SetClipboardText(TransformRowClipboardText(field.GetValue()).c_str());
    }

    template <typename TField>
    void PasteRow(TField& field, const RowCallback<TField>& onChanged)
    {
        typename TField::ValueType value{};
        if (!TryParseTransformRowClipboardText(Platform::GetClipboardText(), value))
            return;
        FinalizeActiveInteractiveEditIfAny();
        field.SetValue(value);
        if (onChanged)
            onChanged(value);
    }

    void ToggleLinkedScale()
    {
        m_LocalScaleLinked = !m_LocalScaleLinked;
        m_HasLocalScaleLinkedLastValue = m_LocalScaleLinked;
        if (m_LocalScaleLinked)
            m_LocalScaleLinkedLastValue = GetCurrentLocalScaleValue();
    }

    void ApplyAllTRSToEntity(ECS::EntityHandle entity,
                             const Mathematics::WorldPosition& pos,
                             const Rendering::Vector3& rotEulerDeg,
                             const Rendering::Vector3& scale)
    {
        ECS::Entity e(m_World, entity);
        if (!e.IsValid())
            return;

        if (const Transform* t = e.Get<Transform>())
        {
            (void)t;
            Quaternion newRot = QuaternionFromEulerXYZDegrees(rotEulerDeg.x, rotEulerDeg.y, rotEulerDeg.z);
            Vector3 newScale(scale.x, scale.y, scale.z);
            Transform updated = Transform::FromTRS(pos, newRot, newScale);
            m_World->AddComponentImmediate(entity, updated);
            TeleportPhysicsBodyToWorldPose(m_World, entity);
        }
    }

    void ApplyAllTRS(const Mathematics::WorldPosition& pos,
                     const Rendering::Vector3& rotEulerDeg,
                     const Rendering::Vector3& scale)
    {
        EnsureMultiEditBaseline();
        const Quaternion primaryRot = QuaternionFromEulerXYZDegrees(rotEulerDeg.x, rotEulerDeg.y, rotEulerDeg.z);
        const Quaternion rotDelta = (primaryRot * m_MultiEditBaseline.primary.localRot.Conjugated()).Normalized();
        const Vector3 primaryScale(scale.x, scale.y, scale.z);
        const Vector3 primaryBaseScale = m_MultiEditBaseline.primary.localScale;
        const Vector3 scaleRatio(
            (primaryBaseScale.x != 0.0f) ? (primaryScale.x / primaryBaseScale.x) : 1.0f,
            (primaryBaseScale.y != 0.0f) ? (primaryScale.y / primaryBaseScale.y) : 1.0f,
            (primaryBaseScale.z != 0.0f) ? (primaryScale.z / primaryBaseScale.z) : 1.0f);

        ApplyAllTRSToEntity(m_Entity, pos, rotEulerDeg, scale);
        for (const auto& ent : m_AdditionalEntities)
        {
            if (const EntityTransformBaseline* base = FindMultiEditBaseline(ent))
            {
                const Mathematics::WorldPosition p = Editor::MoveWithPrimary(base->localPos, m_MultiEditBaseline.primary.localPos, pos);
                const Quaternion r = (rotDelta * base->localRot).Normalized();
                const Vector3 s(
                    base->localScale.x * scaleRatio.x,
                    base->localScale.y * scaleRatio.y,
                    base->localScale.z * scaleRatio.z);
                float32 xDeg = 0.0f, yDeg = 0.0f, zDeg = 0.0f;
                EulerXYZDegreesFromQuaternion(r, xDeg, yDeg, zDeg);
                ApplyAllTRSToEntity(ent,
                                    p,
                                    Rendering::Vector3(xDeg, yDeg, zDeg),
                                    Rendering::Vector3(s.x, s.y, s.z));
            }
        }
    }

    struct EntityTransformBaseline
    {
        ECS::EntityHandle entity{};
        Mathematics::WorldPosition localPos{};
        Quaternion localRot{};
        Vector3 localScale{1.0f, 1.0f, 1.0f};
        Mathematics::Matrix3x3 localBasis{};
        Mathematics::WorldPosition worldPos{};
    };

    void ClearMultiEditBaseline()
    {
        m_MultiEditBaseline.valid = false;
        m_MultiEditBaseline.additional.clear();
    }

    void EnsureMultiEditBaseline()
    {
        if (m_MultiEditBaseline.valid)
        {
            return;
        }

        m_MultiEditBaseline.valid = true;
        m_MultiEditBaseline.primary = CaptureTransformBaseline(m_Entity);
        m_MultiEditBaseline.additional.clear();
        m_MultiEditBaseline.additional.reserve(m_AdditionalEntities.size());
        for (const auto& ent : m_AdditionalEntities)
        {
            if (!ent.IsValid() || !m_World || !m_World->IsValid(ent))
            {
                continue;
            }
            if (!m_World->GetComponent<Transform>(ent))
            {
                continue;
            }
            m_MultiEditBaseline.additional.push_back(CaptureTransformBaseline(ent));
        }
    }

    EntityTransformBaseline CaptureTransformBaseline(ECS::EntityHandle entity) const
    {
        EntityTransformBaseline out{};
        out.entity = entity;
        if (!m_World || !entity.IsValid() || !m_World->IsValid(entity))
        {
            return out;
        }

        if (const Transform* transform = m_World->GetComponent<Transform>(entity))
        {
            out.localPos = transform->GetPosition();
            out.localRot = transform->GetRotation();
            out.localScale = transform->GetScale();
            out.localBasis = transform->Basis;
        }
        out.worldPos = Components::ComputeWorldPose(*m_World, entity).GetPosition();
        return out;
    }

    const EntityTransformBaseline* FindMultiEditBaseline(ECS::EntityHandle entity) const
    {
        for (const auto& base : m_MultiEditBaseline.additional)
        {
            if (base.entity == entity)
            {
                return &base;
            }
        }
        return nullptr;
    }

    void ShowSectionContextMenu(float x, float y)
    {
        if (!m_Window)
            return;
        if (!m_World || !m_Entity.IsValid() || !m_World->IsValid(m_Entity))
            return;

        if (!m_SectionContextMenu)
        {
            m_SectionContextMenu = CreateContextMenu();
            if (!m_SectionContextMenu)
                return;
            m_SectionContextMenu->SetCommandHandler([this](uint32_t cmd) { OnContextMenuCommand(cmd); });
        }

        // As in RowPasteState: a peek-only read risks
        // a permission prompt on web for every right-click, so skip it there.
        bool canPaste = true;
        if (!Platform::ClipboardReadCanPromptUser())
        {
            std::string clip = Platform::GetClipboardText();
            Mathematics::WorldPosition dPos;
            Rendering::Vector3 dRot, dScale;
            canPaste = TryParseTransformClipboardText(clip, dPos, dRot, dScale);
        }

        m_SectionContextMenu->Clear();
        ContextMenuBuilder builder;
        // Avoid '/' in labels — ContextMenuBuilder splits on '/' and would create accidental nested submenus.
        builder.AddItem("Copy All Transform Values",
                        kCmdCopyAll,
                        MenuItemFlag_None,
                        0,
                        EditorIcons::kCopy);
        // A driven Transform takes no edit: Paste and Reset are inactive, with the reason of the rows.
        const bool driven = !m_DrivenNotice.empty();
        const std::string drivenReason = driven ? kDrivenRowReason : "";
        builder.AddItem("Paste All Transform Values",
                        kCmdPasteAll,
                        canPaste && !driven ? MenuItemFlag_None : MenuItemFlag_Disabled,
                        10,
                        EditorIcons::kPaste,
                        {},
                        drivenReason);
        builder.AddItem("---reset", 0, MenuItemFlag_None, 14);
        builder.AddItem("Reset All Transform Values",
                        kCmdResetAll,
                        driven ? MenuItemFlag_Disabled : MenuItemFlag_None,
                        15,
                        EditorIcons::kReset,
                        {},
                        drivenReason);
        builder.Build(m_SectionContextMenu.get());
        m_SectionContextMenu->Show(m_Window, static_cast<int>(x), static_cast<int>(y));
    }

    void OnContextMenuCommand(uint32_t cmd)
    {
        if ((cmd == kCmdResetAll || cmd == kCmdPasteAll) && !m_DrivenNotice.empty())
            return;
        if (cmd == kCmdResetAll)
        {
            ResetAllTransformValues();
        }
        else if (cmd == kCmdCopyAll)
        {
            if (!m_World || !m_Entity.IsValid() || !m_World->IsValid(m_Entity))
                return;
            auto* t = m_World->GetComponent<Transform>(m_Entity);
            if (!t)
                return;
            float xDeg = 0.0f, yDeg = 0.0f, zDeg = 0.0f;
            EulerXYZDegreesFromQuaternion(t->GetRotation(), xDeg, yDeg, zDeg);
            const std::string text = TransformClipboardText(t->GetPosition(), Vector3(xDeg, yDeg, zDeg), t->GetScale(),
                                                            Components::ComputeWorldPose(*m_World, m_Entity).GetPosition());
            Platform::SetClipboardText(text.c_str());
        }
        else if (cmd == kCmdPasteAll)
        {
            std::string clip = Platform::GetClipboardText();
            Mathematics::WorldPosition position;
            Rendering::Vector3 rot, scale;
            if (TryParseTransformClipboardText(clip, position, rot, scale))
            {
                FinalizeActiveInteractiveEditIfAny();
                CommitEdit("Paste Transform", [this, position, rot, scale]() {
                    ApplyAllTRS(position, rot, scale);
                });

                // Force UI refresh so all four rows reflect the pasted values immediately,
                // bypassing the focus/cache guards in the notification path.
                InvalidateFieldValueCache();
                if (m_LocalPos)   m_LocalPos->SetValue(position);
                if (m_LocalRot)   m_LocalRot->SetValue(rot);
                if (m_LocalScale) m_LocalScale->SetValue(scale);
                RefreshFromWorld();
            }
        }
    }

    static constexpr uint32_t kCmdCopyAll  = 3;
    static constexpr uint32_t kCmdPasteAll = 4;
    static constexpr uint32_t kCmdResetAll = 7;

private:
    ECS::World* m_World = nullptr;
    ECS::EntityHandle m_Entity{};
    std::vector<ECS::EntityHandle> m_AdditionalEntities;
    Editor::UndoRedoService* m_Undo = nullptr;
    Editor::EditorChangeNotifications* m_Changes = nullptr;
    Editor::EditorChangeNotifications::SubscriptionToken m_Sub{};
    Platform::Window* m_Window = nullptr;
    // The notice of a component that writes a selected entity's Transform; empty while every row takes edits.
    std::string m_DrivenNotice;

    WorldPositionField* m_LocalPos = nullptr;
    Vector3Field* m_LocalRot = nullptr;
    Vector3Field* m_LocalScale = nullptr;
    WorldPositionField* m_WorldPos = nullptr;

    Editor::UndoRedoService::InteractiveEdit m_ActiveEdit{};
    std::string m_ActiveEditName;

    // PERF: avoid updating fields unless values actually changed.
    bool m_HasLastLocalPos = false;
    bool m_HasLastLocalRot = false;
    bool m_HasLastLocalScale = false;
    bool m_HasLastWorldPos = false;
    Mathematics::WorldPosition m_LastLocalPos{};
    Rendering::Vector3 m_LastLocalRot{};
    Rendering::Vector3 m_LastLocalScale{};
    Mathematics::WorldPosition m_LastWorldPos{};

    // Independent from viewport frame rate: live numeric previews are capped
    // at 30 Hz while transform propagation and gizmo rendering remain uncapped.
    std::chrono::steady_clock::time_point m_LastPreviewRefresh{};

    // Drag-to-adjust state for label dragging
    Label* m_DraggingLabel = nullptr;
    UIElement* m_DraggingRowField = nullptr;
    float m_DragStartX = 0.0f;

    // The header menu: copy, paste and reset of all values.
    std::unique_ptr<INativeContextMenu> m_SectionContextMenu;

    bool m_LocalScaleLinked = false;
    bool m_HasLocalScaleLinkedLastValue = false;
    Rendering::Vector3 m_LocalScaleLinkedLastValue{1.0f, 1.0f, 1.0f};

    struct MultiEditBaseline
    {
        bool valid = false;
        EntityTransformBaseline primary{};
        std::vector<EntityTransformBaseline> additional;
    } m_MultiEditBaseline{};
};

} // anonymous namespace

std::string TransformRowClipboardText(const Vector3& value)
{
    // Six significant digits: short text that Paste reads back.
    constexpr int kClipboardSignificantDigits = 6;
    const std::array<std::string, 3> components = {FormatFloat(value.x, kClipboardSignificantDigits),
                                                   FormatFloat(value.y, kClipboardSignificantDigits),
                                                   FormatFloat(value.z, kClipboardSignificantDigits)};
    return Join(components, ", ");
}

std::string TransformRowClipboardText(const Mathematics::WorldPosition& value)
{
    const std::array<std::string, 3> components = {FormatDouble(value.X), FormatDouble(value.Y), FormatDouble(value.Z)};
    return Join(components, ", ");
}

namespace
{
// The labels of the Copy All lines, in order. Paste applies the first three lines and checks the last.
constexpr std::array<std::string_view, 4> kTransformClipboardLabels = {"Position", "Rotation", "Scale", "World Position"};
constexpr size_t kTransformClipboardAppliedRows = 3;
constexpr size_t kClipboardAxisCount = 3;

// Reads one finite number. A space is accepted only in the thousands groups that the number fields show.
// A comma, a second sign or any other text is refused.
bool TryParseClipboardNumber(std::string_view text, double& out)
{
    const std::string ungrouped = RemoveThousandsSpaces(text);
    const std::string_view number = TrimWhitespaceView(ungrouped);
    // ParseStrictDecimal reads "+-1" as -1.
    if (number.size() > 1 && number[0] == '+' && number[1] == '-')
        return false;
    // A zero before a digit ("000", "007") is a thousands group that a space split from its number.
    const std::string_view digits = number.substr(!number.empty() && (number[0] == '+' || number[0] == '-') ? 1 : 0);
    if (digits.size() > 1 && digits[0] == '0' && digits[1] >= '0' && digits[1] <= '9')
        return false;
    return ParseStrictDecimal(number, out);
}

// Reads exactly out.size() numbers. When the text holds a tab, a newline or a semicolon, these separate the
// numbers. Otherwise a comma separates them, and otherwise a space does.
bool TryParseClipboardNumbers(std::string_view text, std::span<double> out)
{
    std::string normalized(TrimWhitespaceView(text));
    char separator = ' ';
    if (normalized.find_first_of("\t\n;") != std::string::npos)
    {
        separator = '\n';
        std::replace_if(normalized.begin(), normalized.end(), [](char c) { return c == '\t' || c == ';'; }, '\n');
    }
    else if (normalized.find(',') != std::string::npos)
    {
        separator = ',';
    }
    size_t count = 0;
    for (const std::string_view field : Split(normalized, separator))
    {
        if (separator == ' ' && field.empty())
            continue;
        if (count == out.size() || !TryParseClipboardNumber(field, out[count]))
            return false;
        ++count;
    }
    return count == out.size();
}

// A rotation or a scale is a float, so it cannot hold a larger magnitude.
bool IsPastFloatRange(double value)
{
    return std::abs(value) > std::numeric_limits<float>::max();
}

// Reads the Copy All lines, or nine numbers without labels.
bool TryParseTransformClipboardNumbers(std::string_view text, std::span<double> out)
{
    if (text.find(':') == std::string_view::npos)
        return TryParseClipboardNumbers(text, out);
    const std::vector<std::string_view> lines = Split(TrimWhitespaceView(text), '\n');
    if (lines.size() != kTransformClipboardAppliedRows && lines.size() != kTransformClipboardLabels.size())
        return false;
    std::array<double, kClipboardAxisCount> checkedOnly{};
    for (size_t row = 0; row < lines.size(); ++row)
    {
        const std::string_view line = TrimWhitespaceView(lines[row]);
        const size_t colon = line.find(':');
        if (colon == std::string_view::npos || TrimWhitespaceView(line.substr(0, colon)) != kTransformClipboardLabels[row])
            return false;
        const std::span<double> axes = row < kTransformClipboardAppliedRows ? out.subspan(row * kClipboardAxisCount, kClipboardAxisCount)
                                                                            : std::span<double>(checkedOnly);
        if (!TryParseClipboardNumbers(line.substr(colon + 1), axes))
            return false;
    }
    return true;
}
} // namespace

bool TryParseTransformRowClipboardText(const std::string& text, Mathematics::WorldPosition& out)
{
    std::array<double, kClipboardAxisCount> axes{};
    if (!TryParseClipboardNumbers(text, axes))
        return false;
    out = Mathematics::WorldPosition{axes[0], axes[1], axes[2]};
    return true;
}

bool TryParseTransformRowClipboardText(const std::string& text, Vector3& out)
{
    std::array<double, kClipboardAxisCount> axes{};
    if (!TryParseClipboardNumbers(text, axes) || std::any_of(axes.begin(), axes.end(), IsPastFloatRange))
        return false;
    out = Vector3(static_cast<float>(axes[0]), static_cast<float>(axes[1]), static_cast<float>(axes[2]));
    return true;
}

std::string TransformClipboardText(const Mathematics::WorldPosition& localPosition, const Vector3& rotationDegrees,
                                   const Vector3& scale, const Mathematics::WorldPosition& worldPosition)
{
    return "Position: " + TransformRowClipboardText(localPosition) + "\nRotation: " + TransformRowClipboardText(rotationDegrees) +
           "\nScale: " + TransformRowClipboardText(scale) + "\nWorld Position: " + TransformRowClipboardText(worldPosition);
}

bool TryParseTransformClipboardText(const std::string& text, Mathematics::WorldPosition& outPosition,
                                    Vector3& outRotationDegrees, Vector3& outScale)
{
    std::array<double, kTransformClipboardAppliedRows * kClipboardAxisCount> numbers{};
    if (!TryParseTransformClipboardNumbers(text, numbers))
        return false;
    // The rotation and the scale are floats, so a larger magnitude is refused.
    if (std::any_of(numbers.begin() + kClipboardAxisCount, numbers.end(), IsPastFloatRange))
        return false;
    outPosition = Mathematics::WorldPosition{numbers[0], numbers[1], numbers[2]};
    outRotationDegrees = Vector3(static_cast<float>(numbers[3]), static_cast<float>(numbers[4]), static_cast<float>(numbers[5]));
    outScale = Vector3(static_cast<float>(numbers[6]), static_cast<float>(numbers[7]), static_cast<float>(numbers[8]));
    return true;
}

void RegisterTransformInspector()
{
    InspectorFn transformInspector = [](const InspectorContext& ctx)
    {
        if (!ctx.Parent || !ctx.World || !ctx.Entity.IsValid())
        {
            return;
        }

        auto section = std::make_unique<TransformInspectorSection>(ctx);
        ctx.Parent->AddChild(std::move(section));
    };

    InspectorRegistry::Get().RegisterComponentInspector<Transform>(std::move(transformInspector));
}

} // namespace GameEngine
