// Draw order of the world forward pass. A blended draw writes no depth, so every
// depth-writing draw records before every blended draw.

#pragma once

#include "Engine/Rendering/DrawCommand.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/WorldDrawBuilder.h"
#include "Rendering/Materials/MaterialAlphaMode.h"

#include <concepts>
#include <optional>
#include <span>

namespace GameEngine::Engine::Renderer
{

inline bool IsBlendedMaterial(const Material* material)
{
    return material && material->GetAlphaMode() == MaterialAlphaMode::Blend;
}

// The entity keys that a world forward pass walks: the color span of the one class it draws, or every key of
// the view when it draws keys of two spans, which the pass's own filters then sort out. The pass draws the
// order-dependent blends while the sorted transparent pass does not own them.
inline std::span<const WorldDrawBuilder::BatchKey> WorldForwardPassKeys(const WorldDrawBuilder& builder,
                                                                         Rendering::ViewId viewId, bool drawsOpaque,
                                                                         bool drawsTransmissive,
                                                                         bool sortedTransparentActive)
{
    using KeySpan = WorldDrawBuilder::KeySpan;
    if (!drawsOpaque)
        return drawsTransmissive ? builder.GetBatchKeys(viewId, KeySpan::Transmissive)
                                 : std::span<const WorldDrawBuilder::BatchKey>{};
    const bool drawsBlends =
        !sortedTransparentActive && !builder.GetBatchKeys(viewId, KeySpan::OrderDependentBlend).empty();
    const bool drawsGlass = drawsTransmissive && !builder.GetBatchKeys(viewId, KeySpan::Transmissive).empty();
    if (drawsBlends || drawsGlass)
        return builder.GetBatchKeys(viewId);
    return builder.GetBatchKeys(viewId, KeySpan::OpaqueColor);
}

// Build on the render thread during declaration. Recording workers can only read the result.
struct ForwardDrawGroups
{
    static void Prepare(WorldDrawBuilder& builder, Rendering::ViewId viewId,
                        const Rendering::MeshPoolGroupPlan& groups, std::span<const WorldDrawBuilder::BatchKey> keys);
    static std::optional<std::span<const WorldDrawBuilder::BatchKey>> Find(
        const WorldDrawBuilder& builder, Rendering::ViewId viewId,
        const Rendering::MeshPoolGroupPlan& groups, std::span<const WorldDrawBuilder::BatchKey> keys);

  private:
    static bool UsesOpaqueSpan(const WorldDrawBuilder::ViewBatchState& view,
                               std::span<const WorldDrawBuilder::BatchKey> keys);
};

// Calls the recorders for every depth-writing entity and contributor, then for
// every blended entity and contributor. The order of each source stays the same
// in each phase. The recorders apply their own draw guards.
template <typename RecordEntity, typename RecordContributor>
    requires std::invocable<const RecordEntity&, const WorldDrawBuilder::BatchKey&>
        && std::invocable<const RecordContributor&, const DrawCommand&>
void DrainWorldForwardOpaqueFirst(std::span<const WorldDrawBuilder::BatchKey> entities,
                                 std::span<const DrawCommand> contributors,
                                 const RecordEntity& recordEntity,
                                 const RecordContributor& recordContributor)
{
    for (bool blendPhase : {false, true})
    {
        for (const auto& key : entities)
            if (IsBlendedMaterial(key.material) == blendPhase)
                recordEntity(key);
        for (const auto& command : contributors)
            if (IsBlendedMaterial(command.Material) == blendPhase)
                recordContributor(command);
    }
}

} // namespace GameEngine::Engine::Renderer
