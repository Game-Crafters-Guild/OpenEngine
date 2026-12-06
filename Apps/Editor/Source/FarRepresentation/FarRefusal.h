#pragma once

// Why a placement makes no impostor, in the words that the model's list and the Log share
// (designs/rendering/far-representation.md, section 8).

#include "Types/Types.h"

#include <optional>
#include <string>

namespace GameEngine
{
class GUID;
namespace Engine::Renderer
{
struct FarPlacementResult;
}

namespace Editor
{

/// Why a placement of a model whose Impostor switch is on makes no impostor.
struct FarRefusal
{
    enum class Kind : uint8
    {
        NodeWithoutPart,
        PartWithoutMaterial,
        TwoMaterials,
        OverTheLimit,
    };

    Kind Reason = Kind::OverTheLimit;
    /// The submesh that NodeWithoutPart, PartWithoutMaterial and TwoMaterials name; 0 for OverTheLimit.
    uint32 Submesh = 0;

    bool operator==(const FarRefusal&) const = default;
};

/// The refusal of `result`; none while its placement makes an impostor or waits for its parts.
std::optional<FarRefusal> RefusalOf(const Engine::Renderer::FarPlacementResult& result);

/// The reason and its fix, as the end of "2 placements cannot make an impostor: <reason>".
std::string FarRefusalReason(const GUID& model, const FarRefusal& refusal);

/// The name of submesh `submesh` of `model`: its name in the loaded model, else "Submesh <n>".
std::string FarSubmeshName(const GUID& model, uint32 submesh);

} // namespace Editor
} // namespace GameEngine
