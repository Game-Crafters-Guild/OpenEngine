#pragma once

#include "Assets/TextureAlphaFacts.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Types/FunctionRef.h"

#include <cstdint>
#include <optional>

namespace GameEngine
{
// The effective `uBaseColor.a` the fragment stage multiplies into opacity. `opacity` and `baseColor.a` are two
// spellings of one quantity: SyncMaterialOpacityFromDocument folds the property into baseColor.a at registration
// (flooring it at 0), so when the key is present it IS the multiplier. nullopt means the document shape is
// unexpected, so nothing about the alpha can be proven either way.
std::optional<float> DocumentEffectiveBaseAlpha(const MaterialDocument& doc);

// What proves that a Mask document cannot discard, so that it draws as Opaque (MaskDemotionOf).
enum class MaskDemotion : uint8_t
{
    Kept,           // Mask stays: not Mask, or a gate failed, or the albedo is unresolved or may discard
    NoAlbedo,       // no albedo texture: the default white texture samples alpha 1
    NoAlphaChannel, // the albedo has no alpha channel (the header or the export's record)
    LowestAlpha,    // the albedo's decoded lowest alpha stays above the cutoff
};

// True when `doc` is Mask and passes every gate of MaskDemotionOf that does not read the albedo: no surface graph,
// a standard PBR surface, ignoreVertexColor, a base alpha at 1 and a cutoff at most 0.99.
bool MaskDocumentMayDemote(const MaterialDocument& doc);

// True when `doc` names an albedo texture by GUID, so MaskDemotionOf asks for its facts.
bool MaskDocumentNamesAlbedo(const MaterialDocument& doc);

// The one rule by which a Mask document draws as Opaque, for the Player's registration and the export's variant cook:
// opacity = albedo.a * uBaseColor.a * vertexColor.a, so when no albedo texel can fall under the cutoff and the
// multipliers sit at 1, no fragment fails the alpha test. `albedoFacts` is called only when the document names an
// albedo; it resolves that texture as the binder does and returns its facts, or nullopt when it does not resolve.
// Any doubt keeps Mask.
MaskDemotion MaskDemotionOf(const MaterialDocument& doc, FunctionRef<std::optional<TextureAlphaFacts>()> albedoFacts);
} // namespace GameEngine
