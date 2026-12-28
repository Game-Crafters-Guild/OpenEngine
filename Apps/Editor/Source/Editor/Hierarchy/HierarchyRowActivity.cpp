#include "Editor/Hierarchy/HierarchyRowActivity.h"

#include "Components/HierarchyQueries.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Terrain/Terrain.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "SceneView/SceneViewEye.h"
#include "Types/Fnv1a.h"
#include "UI/Controls/TreeView.h"
#include "UI/UIElement.h"

#include <chrono>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
// A row's enable-state classes, read by the panel's sheet (UI/panels/HierarchyPanel.css) and, for
// the row's own class, the play-mode tint in theme/views.css.
constexpr const char* kEntityDisabledRowClass = "entity-disabled";
constexpr const char* kTitleSwitchedOffClass = "hierarchy-title-off";
constexpr const char* kTitleInactiveClass = "hierarchy-title-inactive";
constexpr const char* kIconSwitchedOffClass = "hierarchy-preview-icon-off";
// The Scene View eye's classes (UI/panels/HierarchyPanel.css): closed by the entity itself, or by an ancestor.
constexpr const char* kEyeClass = "hierarchy-eye";
constexpr const char* kEyeHiddenClass = "eye-closed";
constexpr const char* kEyeHiddenByParentClass = "eye-closed-by-parent";

void SetRowStateClass(UIElement& element, const char* className, bool present)
{
    if (present)
        element.AddClass(className);
    else
        element.RemoveClass(className);
}

// The model that the entity draws, which the icon of its row and of a group above it can show.
GUID ShownModelOf(const ECS::World& world, ECS::EntityHandle entity)
{
    const auto* renderer = world.GetComponent<Components::MeshRenderer>(entity);
    return renderer ? renderer->modelAssetGuid.ToGuid() : GUID{};
}

// A hash of the other component values that the row's icon, its tint and its layer field show. Which components the
// entity has is the row provider's to follow.
std::uint64_t ShownValuesOf(const ECS::World& world, ECS::EntityHandle entity)
{
    std::uint64_t hash = Hashing::kFnv1a64OffsetBasis;
    if (const auto* light = world.GetComponent<Components::Light>(entity))
        hash = Hashing::Fnv1a64Value(Hashing::Fnv1a64Value(hash, light->Type), light->Color);
    if (const auto* renderer = world.GetComponent<Components::MeshRenderer>(entity))
    {
        hash = Hashing::Fnv1a64Value(hash, renderer->materialAssetGuid.ToGuid());
        hash = Hashing::Fnv1a64Value(hash, renderer->RenderLayers.Bits);
    }
    if (const auto* terrain = world.GetComponent<Components::Terrain>(entity))
        hash = Hashing::Fnv1a64Value(hash, terrain->Domain);
    return hash;
}

// The title dims for an entity switched off itself and less for one inactive under a switched-off
// ancestor, with the state in words as its tooltip; the icon, the entity's own switch, dims only for
// an entity switched off itself. A pooled row drops what it carried for the entity it showed before.
void ApplyRowActivity(UIElement& row, ECS::World& world, const EntityActivity& activity)
{
    const bool inactive = activity.SwitchedOn && !activity.ActiveInHierarchy;
    SetRowStateClass(row, kEntityDisabledRowClass, !activity.SwitchedOn);
    for (const auto& child : row.GetChildren())
    {
        if (!child)
            continue;
        if (child->HasClass("tree-title"))
        {
            SetRowStateClass(*child, kTitleSwitchedOffClass, !activity.SwitchedOn);
            SetRowStateClass(*child, kTitleInactiveClass, inactive);
            child->SetTooltip(EntityActivityReason(world, activity));
        }
        else if (child->HasClass("hierarchy-preview-icon"))
        {
            SetRowStateClass(*child, kIconSwitchedOffClass, !activity.SwitchedOn);
        }
    }
}

// The eye shows its own state closed, an ancestor's dimmer, and an open eye only on hover; its
// tooltip says what a click does or which ancestor hides the entity.
void ApplyRowEye(UIElement& row, ECS::World& world, const SceneViewEyeState& eye)
{
    for (const auto& child : row.GetChildren())
    {
        if (!child || !child->HasClass(kEyeClass))
            continue;
        SetRowStateClass(*child, kEyeHiddenClass, eye.HiddenSelf);
        SetRowStateClass(*child, kEyeHiddenByParentClass, eye.HiddenByParent);
        child->SetTooltip(SceneViewEyeTooltip(world, eye));
    }
}
} // namespace

void HierarchyRowActivity::Present(ECS::World& world, ECS::EntityHandle entity, std::uint64_t treeId, UIElement& row)
{
    const EntityActivity activity = DescribeEntityActivity(world, entity);
    const SceneViewEyeState eye = DescribeSceneViewEye(world, entity);
    m_Shown[treeId] = {entity, activity, eye, ShownModelOf(world, entity), ShownValuesOf(world, entity), m_Refreshes};
    ApplyRowActivity(row, world, activity);
    ApplyRowEye(row, world, eye);
}

void HierarchyRowActivity::AwaitIconAsset(std::uint64_t treeId, std::shared_future<SharedPtr<Asset>> load)
{
    std::erase_if(m_AwaitedIcons, [treeId](const AwaitedIconAsset& icon) { return icon.TreeId == treeId; });
    m_AwaitedIcons.push_back({treeId, std::move(load)});
}

void HierarchyRowActivity::MarkLoadedIcons(TreeChangeTrackingProvider& provider)
{
    std::erase_if(m_AwaitedIcons,
                  [&provider](const AwaitedIconAsset& icon)
                  {
                      if (icon.Load.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                          return false;
                      // After a failed load, a bind would only start the next one.
                      if (icon.Load.get())
                          provider.MarkChanged(icon.TreeId);
                      return true;
                  });
}

void HierarchyRowActivity::AddHeldRowsAbove(ECS::World& world, ECS::EntityHandle entity)
{
    for (const auto& [treeId, shown] : m_Shown)
    {
        if (Components::IsDescendantOf(world, entity, shown.Entity))
            m_Moved.push_back(treeId);
    }
}

void HierarchyRowActivity::Refresh(ECS::World& world, const TreeView& tree, TreeChangeTrackingProvider& provider)
{
    MarkLoadedIcons(provider);
    const std::size_t version = world.GetStructuralChangeVersion();
    if (m_HasStructuralVersion && version == m_StructuralVersion)
        return;
    m_StructuralVersion = version;
    m_HasStructuralVersion = true;

    ++m_Refreshes;
    m_Moved.clear();
    tree.CollectBoundIds(m_Held);
    for (const std::uint64_t id : m_Held)
    {
        const auto shown = m_Shown.find(id);
        if (shown == m_Shown.end())
            continue;
        shown->second.HeldAtRefresh = m_Refreshes;
        if (!world.IsValid(shown->second.Entity))
            continue;
        const EntityActivity activity = DescribeEntityActivity(world, shown->second.Entity);
        const SceneViewEyeState eye = DescribeSceneViewEye(world, shown->second.Entity);
        const GUID model = ShownModelOf(world, shown->second.Entity);
        const std::uint64_t values = ShownValuesOf(world, shown->second.Entity);
        if (activity == shown->second.Activity && eye == shown->second.Eye && model == shown->second.Model &&
            values == shown->second.Values)
            continue;
        if (model != shown->second.Model)
            AddHeldRowsAbove(world, shown->second.Entity);
        shown->second.Activity = activity;
        shown->second.Eye = eye;
        shown->second.Model = model;
        shown->second.Values = values;
        m_Moved.push_back(id);
    }
    std::erase_if(m_Shown, [this](const auto& entry) { return entry.second.HeldAtRefresh != m_Refreshes; });
    if (!m_Moved.empty())
        provider.MarkChangedBatch(m_Moved);
}

} // namespace GameEngine::Editor
