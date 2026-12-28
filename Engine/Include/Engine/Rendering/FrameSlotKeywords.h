#pragma once

#include "Rendering/Materials/Shader/ShaderVariantKey.h"
#include "Types/StringId.h"

#include <cstdint>
#include <string_view>

namespace GameEngine::Engine::Renderer
{
// A set-0 slot that RenderServices::BuildPassResourcesRG fills only on a pass that has the slot's keyword.
struct FrameSlotKeyword
{
    std::string_view Name;
    StringId NameId;
    ::GameEngine::Rendering::MaterialKeyword Keyword;
    std::string_view KeywordName;
};

namespace FrameSlotDetail
{
using ::GameEngine::Rendering::MaterialKeyword;
constexpr FrameSlotKeyword Slot(std::string_view name, MaterialKeyword keyword, std::string_view keywordName)
{
    return {name, HashStringId(name), keyword, keywordName};
}
} // namespace FrameSlotDetail

// Every slot that a keyword block of BuildPassResourcesRG writes. A slot that the pass fills on every pass
// (ge_sceneDepth, ge_skyBackdrop, ge_gtao) is not in the table.
inline constexpr FrameSlotKeyword kFrameSlotKeywords[] = {
    FrameSlotDetail::Slot("ge_volumetricFogIrradiance", ::GameEngine::Rendering::MaterialKeyword::VolumetricFog, "VolumetricFog"),
    FrameSlotDetail::Slot("ge_volumetricFog", ::GameEngine::Rendering::MaterialKeyword::VolumetricFog, "VolumetricFog"),
    FrameSlotDetail::Slot("ge_volumetricClouds", ::GameEngine::Rendering::MaterialKeyword::VolumetricClouds, "VolumetricClouds"),
    FrameSlotDetail::Slot("ge_rtShadowMask", ::GameEngine::Rendering::MaterialKeyword::RTShadowMask, "RTShadowMask"),
    FrameSlotDetail::Slot("ge_screenSpaceShadowMask", ::GameEngine::Rendering::MaterialKeyword::ScreenSpaceShadows, "ScreenSpaceShadows"),
    FrameSlotDetail::Slot("ge_sceneColor", ::GameEngine::Rendering::MaterialKeyword::SceneColorGrab, "SceneColorGrab"),
    FrameSlotDetail::Slot("ge_shadowMapArray", ::GameEngine::Rendering::MaterialKeyword::Shadows, "Shadows"),
    FrameSlotDetail::Slot("ge_shadowMapRaw", ::GameEngine::Rendering::MaterialKeyword::Shadows, "Shadows"),
    FrameSlotDetail::Slot("ge_shadowMomentsArray", ::GameEngine::Rendering::MaterialKeyword::Shadows, "Shadows"),
    FrameSlotDetail::Slot("ge_transmittanceShadowArray", ::GameEngine::Rendering::MaterialKeyword::Shadows, "Shadows"),
    FrameSlotDetail::Slot("ge_areaShadowMap", ::GameEngine::Rendering::MaterialKeyword::Shadows, "Shadows"),
    FrameSlotDetail::Slot("ge_areaShadowMapRaw", ::GameEngine::Rendering::MaterialKeyword::Shadows, "Shadows"),
    FrameSlotDetail::Slot("ge_spotShadowMap", ::GameEngine::Rendering::MaterialKeyword::Shadows, "Shadows"),
    FrameSlotDetail::Slot("ge_pointShadowMap", ::GameEngine::Rendering::MaterialKeyword::Shadows, "Shadows"),
    FrameSlotDetail::Slot("ge_irradianceCube", ::GameEngine::Rendering::MaterialKeyword::IBL, "IBL"),
    FrameSlotDetail::Slot("ge_prefilterCube", ::GameEngine::Rendering::MaterialKeyword::IBL, "IBL"),
    FrameSlotDetail::Slot("ge_brdfLUT", ::GameEngine::Rendering::MaterialKeyword::IBL, "IBL"),
    FrameSlotDetail::Slot("ge_irradianceCubeTex", ::GameEngine::Rendering::MaterialKeyword::IBL, "IBL"),
    FrameSlotDetail::Slot("ge_prefilterCubeTex", ::GameEngine::Rendering::MaterialKeyword::IBL, "IBL"),
    FrameSlotDetail::Slot("ge_brdfLUTTex", ::GameEngine::Rendering::MaterialKeyword::IBL, "IBL"),
    FrameSlotDetail::Slot("ge_iblSampler", ::GameEngine::Rendering::MaterialKeyword::IBL, "IBL"),
    FrameSlotDetail::Slot("ge_ddgiIrradianceAtlas", ::GameEngine::Rendering::MaterialKeyword::DDGI, "DDGI"),
    FrameSlotDetail::Slot("ge_ddgiDepthAtlas", ::GameEngine::Rendering::MaterialKeyword::DDGI, "DDGI"),
    FrameSlotDetail::Slot("ge_ddgiIrradianceAtlasFine", ::GameEngine::Rendering::MaterialKeyword::DDGI, "DDGI"),
    FrameSlotDetail::Slot("ge_ddgiDepthAtlasFine", ::GameEngine::Rendering::MaterialKeyword::DDGI, "DDGI"),
    FrameSlotDetail::Slot("ge_ddgiRoughAtlas", ::GameEngine::Rendering::MaterialKeyword::DDGI, "DDGI"),
    FrameSlotDetail::Slot("ge_ddgiGlossyAtlas", ::GameEngine::Rendering::MaterialKeyword::DDGI, "DDGI"),
    FrameSlotDetail::Slot("ge_ddgiRoughAtlasFine", ::GameEngine::Rendering::MaterialKeyword::DDGI, "DDGI"),
    FrameSlotDetail::Slot("ge_ddgiGlossyAtlasFine", ::GameEngine::Rendering::MaterialKeyword::DDGI, "DDGI"),
    FrameSlotDetail::Slot("ge_ddgiResolveRough", ::GameEngine::Rendering::MaterialKeyword::DDGI, "DDGI"),
    FrameSlotDetail::Slot("ge_ddgiResolveGlossy", ::GameEngine::Rendering::MaterialKeyword::DDGI, "DDGI"),
    FrameSlotDetail::Slot("ge_ddgiResolveIrradiance", ::GameEngine::Rendering::MaterialKeyword::DDGI, "DDGI"),
    FrameSlotDetail::Slot("ge_ddgiResolveRoughTex", ::GameEngine::Rendering::MaterialKeyword::DDGI, "DDGI"),
    FrameSlotDetail::Slot("ge_ddgiResolveGlossyTex", ::GameEngine::Rendering::MaterialKeyword::DDGI, "DDGI"),
    FrameSlotDetail::Slot("ge_ddgiResolveIrradianceTex", ::GameEngine::Rendering::MaterialKeyword::DDGI, "DDGI"),
};

// The table entry of a slot name, or null.
inline const FrameSlotKeyword* FindFrameSlotKeyword(StringId name)
{
    for (const FrameSlotKeyword& slot : kFrameSlotKeywords)
    {
        if (slot.NameId == name)
            return &slot;
    }
    return nullptr;
}

// Why a binding that no draw or pass provides is unfilled.
enum class UnresolvedSlotCase : uint8_t
{
    Failed,   // A provider did not fill it: a Warning or an Error.
    Expected, // A set-0 frame slot whose keyword the pass does not have: the pass leaves it out on purpose.
};

// Expected only for a set-0 slot of the table on a pass without the slot's keyword.
inline UnresolvedSlotCase ClassifyUnresolvedFrameSlot(uint32_t set, StringId name,
                                                      ::GameEngine::Rendering::MaterialKeyword passKeywords)
{
    if (set != 0)
        return UnresolvedSlotCase::Failed;
    const FrameSlotKeyword* slot = FindFrameSlotKeyword(name);
    if (!slot || ::GameEngine::Rendering::HasKeyword(passKeywords, slot->Keyword))
        return UnresolvedSlotCase::Failed;
    return UnresolvedSlotCase::Expected;
}
} // namespace GameEngine::Engine::Renderer
