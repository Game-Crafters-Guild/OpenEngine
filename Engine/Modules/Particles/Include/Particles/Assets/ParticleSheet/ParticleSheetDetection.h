#pragma once

#include "Particles/Assets/ParticleSheet/ParticleSheetDocument.h"

#include <optional>
#include <span>
#include <string>

namespace GameEngine::Particles
{

/// What the detection reads of one texture: its file name and whether it stores an alpha channel.
struct ParticleSheetTextureEvidence
{
    std::string FileName;
    bool UsesAlpha = false;
};

/// The packing a pair of light maps has, or none, with the reason a user reads.
struct ParticleSheetPackingDetection
{
    std::optional<ParticleSheetPacking> Packing;
    /// What told the packing when there is one; otherwise why no packing fits, and the fix.
    std::string Explanation;
};

/// Which of the textures a user picked is the color texture and which are the light maps, and their packing.
struct ParticleSheetTextureDetection
{
    /// Indices into the picked textures; -1 for no color texture, and for every role when none fits.
    int32 Color = -1;
    int32 LightMapA = -1;
    int32 LightMapB = -1;
    ParticleSheetPackingDetection Packing;
};

/// The roles of two or three picked textures and the light maps' packing, from the names (`_pos`/`_neg`, `_RTBA`/`_LBFE`,
/// `_TLR`/`_BBF`), else from the alpha: of two unnamed textures the one with alpha is map A. Three textures need names
/// for both light maps; the third is the color texture.
ParticleSheetTextureDetection DetectParticleSheetTextures(std::span<const ParticleSheetTextureEvidence> textures);

} // namespace GameEngine::Particles
