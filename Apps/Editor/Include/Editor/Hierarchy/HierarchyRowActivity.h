#pragma once

#include "AssetCore/GUID.h"
#include "ECS/ECS.h"
#include "Editor/Hierarchy/HierarchyEnableState.h"
#include "SceneView/SceneViewEye.h"
#include "Types/Types.h"

#include <cstddef>
#include <cstdint>
#include <future>
#include <unordered_map>
#include <vector>

namespace GameEngine
{
class Asset;
class TreeChangeTrackingProvider;
class TreeView;
class UIElement;
} // namespace GameEngine

namespace GameEngine::ECS
{
class World;
} // namespace GameEngine::ECS

namespace GameEngine::Editor
{

/// Marks, on the tree's provider, each held row whose entity's enable state, Scene View eye or shown component values
/// (light, model, material, layers, terrain domain) changed since its bind; it compares after a structure change. It
/// keeps tree ids and never rows, because the tree destroys pooled rows.
class HierarchyRowActivity
{
  public:
    /// Shows `entity`'s state on `row`, the row the tree has just bound to `treeId`.
    void Present(ECS::World& world, ECS::EntityHandle entity, std::uint64_t treeId, UIElement& row);

    /// The icon of `treeId`'s row needs the asset that `load` brings: the next Refresh after a load that succeeded
    /// marks the row.
    void AwaitIconAsset(std::uint64_t treeId, std::shared_future<SharedPtr<Asset>> load);

    /// When the world's structural version has moved since the last call, marks on `provider` the ids
    /// of the rows `tree` holds whose entity's state differs from the one last shown, and forgets the
    /// ids of rows it no longer holds. Otherwise it marks only the rows whose icon asset came.
    void Refresh(ECS::World& world, const TreeView& tree, TreeChangeTrackingProvider& provider);

  private:
    struct Shown
    {
        ECS::EntityHandle Entity{};
        EntityActivity Activity{};
        SceneViewEyeState Eye{};
        GUID Model{};
        std::uint64_t Values = 0; // a hash of the other shown component values
        std::uint64_t HeldAtRefresh = 0; // the last refresh that found the id's row held
    };

    struct AwaitedIconAsset
    {
        std::uint64_t TreeId = 0;
        std::shared_future<SharedPtr<Asset>> Load;
    };

    void MarkLoadedIcons(TreeChangeTrackingProvider& provider);
    // Adds the rows above `entity`'s to m_Moved: a group with no model of its own shows the first one below it.
    void AddHeldRowsAbove(ECS::World& world, ECS::EntityHandle entity);

    std::unordered_map<std::uint64_t, Shown> m_Shown;
    std::vector<AwaitedIconAsset> m_AwaitedIcons;
    std::vector<std::uint64_t> m_Held;  // reused across refreshes
    std::vector<std::uint64_t> m_Moved; // reused across refreshes
    std::uint64_t m_Refreshes = 0;
    std::size_t m_StructuralVersion = 0;
    bool m_HasStructuralVersion = false;
};

} // namespace GameEngine::Editor
