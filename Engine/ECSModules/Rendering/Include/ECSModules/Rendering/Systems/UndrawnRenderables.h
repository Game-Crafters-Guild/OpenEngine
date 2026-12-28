#pragma once

#include "AssetCore/GUID.h"
#include "ECS/ECS.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Rendering/Core/GPUScene.h"
#include "Types/FunctionRef.h"
#include "Types/Types.h"

#include <array>
#include <cstddef>
#include <span>
#include <vector>

namespace GameEngine::Engine::Renderer
{

/// What a renderer of the world lacks to be drawn. Each enabled renderer has exactly one state.
enum class RenderableState : uint8
{
    Drawn,
    // A pass tries one again when what it lacks is here.
    PendingMesh,     ///< Its mesh handle names no registered mesh. Only a write of its MeshRenderer brings one.
    PendingMaterial, ///< It names a material that is not registered.
    PendingPipeline, ///< The pipeline of its material compiles.
    PendingGpuIndex, ///< Its mesh or its material has no row in the GPU tables.
    PendingPose,     ///< It has no world transform yet, or no skin palette in this frame.
    // Nothing loads for these. A pass tries one again when what it lacks can have come.
    WaitsForMesh,     ///< It has no mesh handle. A write of its MeshRenderer brings one.
    WaitsForMaterial, ///< Neither it nor its mesh names a material. A write of either brings one.
    Refused,          ///< The GPU scene holds its row limit. A free row lets it in.
    HeldByHlod,       ///< Its HLOD cluster draws the other set. A full pass follows each flip.
    Count
};

/// True for a renderer that a pass tries again when its mesh, material, pipeline or pose is here.
constexpr bool IsPending(RenderableState state)
{
    return state >= RenderableState::PendingMesh && state <= RenderableState::PendingPose;
}

/// The renderers of one world that the last pass did not draw, one entry for each. Together with the renderers that own
/// a GPU scene row they are every enabled renderer of the world, so a pass of the changed records can check that it
/// missed none.
class UndrawnRenderables
{
  public:
    struct Entry
    {
        ECS::EntityHandle Entity;
        Rendering::MeshGPUHandle Mesh;
        /// The material that it names itself or through its mesh. Null when it names none.
        GUID Material;
        /// The renderer's term of the content digest. It cannot be computed again once the renderer is destroyed.
        uint64 DigestTerm = 0;
        /// The row that the renderer keeps, or kInvalidInstanceIndex.
        uint32 Slot = Rendering::GPUScene::kInvalidInstanceIndex;
        RenderableState State = RenderableState::Drawn;

        bool OwnsRow() const { return Slot != Rendering::GPUScene::kInvalidInstanceIndex; }
    };

    void Clear();

    /// Adds entries of renderers that have none.
    void Add(std::span<const Entry> entries);

    /// Removes the entries of `entities`, which is in handle order, and of each renderer that `isGone` names. Returns
    /// the sum of the digest terms of the removed entries that own no row.
    uint64 Remove(std::span<const ECS::EntityHandle> entities);
    uint64 RemoveIf(FunctionRef<bool(const Entry&)> isGone);

    /// In handle order.
    std::span<const Entry> Entries() const { return m_Entries; }
    uint32 Count(RenderableState state) const { return m_Counts[static_cast<std::size_t>(state)]; }
    uint32 PendingCount() const;
    /// The entries that own no row. The others are counted with the rows.
    uint32 RowlessCount() const { return m_Rowless; }
    /// True when `entity` has an entry that owns a row.
    bool OwnsRow(ECS::EntityHandle entity) const;

  private:
    std::vector<Entry> m_Entries;
    std::array<uint32, static_cast<std::size_t>(RenderableState::Count)> m_Counts{};
    uint32 m_Rowless = 0;
};

} // namespace GameEngine::Engine::Renderer
