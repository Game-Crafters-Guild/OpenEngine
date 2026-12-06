#include "FarRepresentation/FarRefusal.h"

#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Core/Engine.h"
#include "Engine/Rendering/FarRepresentation/FarPlacementResults.h"
#include "Engine/Rendering/FarRepresentation/FarRepresentationPlacement.h"

#include <format>

namespace GameEngine::Editor
{

std::optional<FarRefusal> RefusalOf(const Engine::Renderer::FarPlacementResult& result)
{
    using Engine::Renderer::FarPlacementState;
    switch (result.Placement.State)
    {
    case FarPlacementState::NodeWithoutPart:
        return FarRefusal{FarRefusal::Kind::NodeWithoutPart, result.Placement.Submesh};
    case FarPlacementState::PartWithoutMaterial:
        return FarRefusal{FarRefusal::Kind::PartWithoutMaterial, result.Placement.Submesh};
    case FarPlacementState::TwoMaterials:
        return FarRefusal{FarRefusal::Kind::TwoMaterials, result.Placement.Submesh};
    case FarPlacementState::Formed:
        return result.Admitted ? std::nullopt : std::optional<FarRefusal>(FarRefusal{});
    case FarPlacementState::PartsPending:
    case FarPlacementState::NothingDrawn: return std::nullopt;
    }
    return std::nullopt;
}

std::string FarRefusalReason(const GUID& model, const FarRefusal& refusal)
{
    const std::string submesh = FarSubmeshName(model, refusal.Submesh);
    switch (refusal.Reason)
    {
    case FarRefusal::Kind::NodeWithoutPart:
        return std::format("a node of the {} submesh has no part. Restore the removed part, or turn off every part "
                           "that draws {}.",
                           submesh, submesh);
    case FarRefusal::Kind::PartWithoutMaterial:
        return std::format("a part of the {} submesh draws no material. Give the part a material, or turn it off.",
                           submesh);
    case FarRefusal::Kind::TwoMaterials:
        return std::format("the {} submesh draws two materials. Give its parts the same material.", submesh);
    case FarRefusal::Kind::OverTheLimit:
        return std::format("over the limit. A model has at most {} impostors, one for each of its first {} combinations "
                           "of materials, and a placement whose combination ranks after them gets none. Use the "
                           "materials of another placement of this model.",
                           Engine::Renderer::kMaxFarFormsPerModel, Engine::Renderer::kMaxFarFormsPerModel);
    }
    return {};
}

std::string FarSubmeshName(const GUID& model, uint32 submesh)
{
    const SharedPtr<Asset> asset = EngineCore::GetInstance().GetAssetManager().GetAsset(model);
    const auto* loaded = dynamic_cast<const ModelAsset*>(asset.get());
    if (loaded && submesh < loaded->GetMeshCount() && !loaded->GetMesh(submesh).Name.empty())
        return loaded->GetMesh(submesh).Name;
    return std::format("Submesh {}", submesh);
}

} // namespace GameEngine::Editor
