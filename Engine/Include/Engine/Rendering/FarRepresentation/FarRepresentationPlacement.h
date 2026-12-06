#pragma once

// The placement that asks for a far form (designs/rendering/far-representation.md, 3f, 3h and 4f): a root with
// the far mark (FarRepresentation) and the parts below it that draw its model. It asks only while its model's
// Impostor switch is on. The combination is formed from the parts as they are resolved, never from the fields
// of a file.

#include "AssetCore/GUID.h"
#include "Assets/FarRepresentationCache.h"
#include "ECS/ECS.h"
#include "Types/FunctionRef.h"
#include "Types/Types.h"

#include <span>

namespace GameEngine
{
class AssetManager;
class AssetRegistry;
class ModelAsset;
namespace ECS
{
class World;
}
namespace Rendering
{
class MeshGPURegistry;
}
namespace Scene
{
struct SceneDocument;
}
} // namespace GameEngine

namespace GameEngine::Engine::Renderer
{

/// The most far forms one model has. A combination past it draws the model's mesh levels.
inline constexpr uint32 kMaxFarFormsPerModel = 8u;

/// A root with FarRepresentation and its counted parts: each MeshRenderer at or below the root that draws
/// the root's model, has the root as its nearest FarRepresentation of that model, is on with its entity,
/// and draws color (a ShadowsOnly part does not count).
struct FarPlacementParts
{
    ECS::EntityHandle Root;
    GUID Model;
    Vector<ECS::EntityHandle> Parts;
};

/// Whether a placement forms a combination, and why it forms none.
enum class FarPlacementState : uint8
{
    Formed,              ///< every counted part resolved; Combination holds the materials
    PartsPending,        ///< the model, a part's mesh or a part's material is not resolved yet
    NothingDrawn,        ///< no counted part draws a submesh of the model
    NodeWithoutPart,     ///< a node of a drawn submesh (FarCombinationResult::Submesh) has no counted part
    PartWithoutMaterial, ///< a part of a drawn submesh (FarCombinationResult::Submesh) draws no material
    TwoMaterials,        ///< two counted parts draw one submesh (FarCombinationResult::Submesh) with two materials
};

/// What FormFarCombination finds for one placement.
struct FarCombinationResult
{
    FarPlacementState State = FarPlacementState::PartsPending;
    /// Per submesh in order, the material its counted parts draw, or null where none draws it. Set only
    /// when State is Formed.
    FarCombination Combination;
    /// The submesh that NodeWithoutPart, PartWithoutMaterial and TwoMaterials name.
    uint32 Submesh = 0;
};

/// The per-submesh counts FormFarCombination fills, kept by the caller across placements so that forming
/// allocates once per model size, not once per placement.
struct FarCombinationScratch
{
    Vector<GUID> Materials;
    Vector<uint32> DrawingParts;
    Vector<uint32> PartsWithoutMaterial;
    Vector<uint8> TwoMaterials;
};

/// Subscribes the lifecycle events that FarPlacementResults reads: FarRepresentation, MeshRenderer and Parent, with
/// their disable tags. World bootstrap only, before systems run.
void EnableFarPlacementLifecycleEvents(ECS::World& world);

/// A part that draws a model, counts as a placement's part would, and has no root of that model at or above it:
/// it draws its mesh levels and never an impostor.
struct FarUnplacedPart
{
    ECS::EntityHandle Part;
    GUID Model;
};

/// What GatherFarPlacements finds in one pass over a world's MeshRenderers.
struct FarPlacementGather
{
    Vector<FarPlacementParts> Placements;
    Vector<FarUnplacedPart> Unplaced;
};

/// Every placement of `world` whose model `follows` accepts, in the order of its roots, and every part of such a
/// model that belongs to none. A part belongs to the nearest root at or above it whose FarRepresentation names the
/// part's model. A root or a part of another model is skipped before the hierarchy walk and allocates nothing.
/// Main thread, outside an ECS wave.
FarPlacementGather GatherFarPlacements(ECS::World& world, FunctionRef<bool(const GUID&)> follows);

/// Whether `model`'s Impostor switch (assets.lod.impostor) is on, read with one kv read; false for a model the
/// registry does not hold.
bool IsImpostorOn(const AssetRegistry& registry, const GUID& model);

/// The counted parts of `placement` that the reason of `result` names, from the placement's own parts: for
/// TwoMaterials every part that draws its submesh, for PartWithoutMaterial the parts of its submesh that draw no
/// material, none for every other state.
Vector<ECS::EntityHandle> FarReasonParts(const ECS::World& world, const FarPlacementParts& placement,
                                         const Rendering::MeshGPURegistry& registry, const FarCombinationResult& result);

/// Per submesh of `model`, the nodes that draw it: its own node and each extra placement.
Vector<uint32> CountFarModelNodes(const ModelAsset& model);

/// The combination of one placement (3h). A part's material is the one it draws (DrawnMaterialGuid).
/// `nodesPerSubmesh` is CountFarModelNodes of the model; empty while the model is not loaded, which leaves a
/// placement with parts pending. Pending wins over every other state but NothingDrawn.
FarCombinationResult FormFarCombination(const ECS::World& world, const FarPlacementParts& placement,
                                        const Rendering::MeshGPURegistry& registry,
                                        std::span<const uint32> nodesPerSubmesh, FarCombinationScratch& scratch);

/// One combination of a model and the number of placements that form it.
struct FarCombinationCount
{
    GUID Model;
    FarCombination Combination;
    uint32 Placements = 0;
    /// How far a camera in a placement's scene can stand from it, in the model's units: from the root to the farthest
    /// corner of the box of the scene's entity positions, over the root's largest axis scale. The largest placement's.
    float Reach = 0.0f;
};

/// Adds to `counts` the combinations that the complete placements of `document` form, with their reach. It puts the
/// document into a scratch world and binds each part only to a model the registry already holds: it loads nothing and
/// waits for nothing, and a placement of another model is not counted. Main thread.
void CountFarCombinations(const Scene::SceneDocument& document, const Rendering::MeshGPURegistry& registry,
                          AssetManager& assets, Vector<FarCombinationCount>& counts);

/// One combination of a model as the bound ranks it: its identity (ComputeFarIdentityHash) and the number of
/// placements of it in the build's content; 0 when only a scene outside the build places it.
struct FarCombinationRank
{
    uint64 Identity = 0;
    uint32 BuildPlacements = 0;
};

/// The identities that get far forms, at most kMaxFarFormsPerModel, in rank order (3h): the build's content
/// first, most placements first, then the rest; ties by identity. The input order does not change the result.
Vector<uint64> AdmitFarCombinations(std::span<const FarCombinationRank> combinations);

/// The models that the far marks of `world` name, each once, so that a build can load them before it counts the
/// placements (CountFarCombinations). Main thread.
Vector<GUID> FarPlacedModels(ECS::World& world);

/// The combinations of `counts` that the bound admits when `counts` is the whole of the build's content: per model,
/// AdmitFarCombinations of its combinations ranked by their placements. In the order of `counts`.
Vector<FarCombinationCount> AdmitBuiltFarCombinations(std::span<const FarCombinationCount> counts);

} // namespace GameEngine::Engine::Renderer
