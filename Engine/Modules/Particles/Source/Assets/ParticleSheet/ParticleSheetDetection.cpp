#include "Particles/Assets/ParticleSheet/ParticleSheetDetection.h"

#include "Particles/Assets/ParticleSheet/ParticleSheetAuthoring.h"
#include "Types/StringUtils.h"

#include <array>
#include <format>
#include <string_view>
#include <vector>

namespace GameEngine::Particles
{
namespace
{
enum class LightMapRole : uint8
{
    A,
    B,
};

/// What a texture's name says: which packing and which light map.
struct NameHint
{
    ParticleSheetPacking Packing = ParticleSheetPacking::SignedAxes;
    LightMapRole Role = LightMapRole::A;
};

struct NameToken
{
    std::string_view Word;
    NameHint Hint;
};

constexpr std::array<NameToken, 8> kNameTokens = {{
    {"pos", {ParticleSheetPacking::SignedAxes, LightMapRole::A}},
    {"positive", {ParticleSheetPacking::SignedAxes, LightMapRole::A}},
    {"neg", {ParticleSheetPacking::SignedAxes, LightMapRole::B}},
    {"negative", {ParticleSheetPacking::SignedAxes, LightMapRole::B}},
    {"rtba", {ParticleSheetPacking::RightTopBackRgba, LightMapRole::A}},
    {"lbfe", {ParticleSheetPacking::RightTopBackRgba, LightMapRole::B}},
    {"tlr", {ParticleSheetPacking::TopLeftRightBottomBackFront, LightMapRole::A}},
    {"bbf", {ParticleSheetPacking::TopLeftRightBottomBackFront, LightMapRole::B}},
}};

// The words of a file name without its extension: lower case, split at every character that is not
// a letter or a digit ("Smoke_RTBA.png" has "smoke" and "rtba").
std::vector<std::string> NameWords(std::string_view fileName)
{
    const size_t dot = fileName.rfind('.');
    const std::string_view stem = dot == std::string_view::npos ? fileName : fileName.substr(0, dot);
    std::vector<std::string> words;
    std::string word;
    for (const char c : stem)
    {
        if (IsAsciiAlphanumeric(c))
        {
            word.push_back(c);
            continue;
        }
        if (!word.empty())
            words.push_back(ToLowerAscii(word));
        word.clear();
    }
    if (!word.empty())
        words.push_back(ToLowerAscii(word));
    return words;
}

// The hint of the last word of `fileName` that is a light-map word, so "Pos_Smoke_neg" reads as map B.
std::optional<NameHint> HintOf(std::string_view fileName)
{
    std::optional<NameHint> hint;
    for (const std::string& word : NameWords(fileName))
        for (const NameToken& token : kNameTokens)
            if (word == token.Word)
                hint = token.Hint;
    return hint;
}

ParticleSheetPackingDetection Fits(ParticleSheetPacking packing, std::string explanation)
{
    return {packing, std::move(explanation)};
}

ParticleSheetPackingDetection FitsNone(std::string explanation)
{
    return {std::nullopt, std::move(explanation)};
}

// The packing the names give, when they give one and name each light map once.
ParticleSheetPackingDetection PackingFromNames(const ParticleSheetTextureEvidence& lightMapA,
                                               const std::optional<NameHint>& hintA,
                                               const ParticleSheetTextureEvidence& lightMapB,
                                               const std::optional<NameHint>& hintB)
{
    if (hintA && hintB && hintA->Role == hintB->Role)
        return FitsNone(std::format("both \"{}\" and \"{}\" are named for light map {}; rename one of them for light "
                                    "map {}",
                                    lightMapA.FileName, lightMapB.FileName, hintA->Role == LightMapRole::A ? 'A' : 'B',
                                    hintA->Role == LightMapRole::A ? 'B' : 'A'));
    if (hintA && hintB && hintA->Packing != hintB->Packing)
        return FitsNone(std::format("\"{}\" is named for {} and \"{}\" for {}; rename one of them, or pick the "
                                    "channels in the Light Map Channels list",
                                    lightMapA.FileName, ParticleSheetPackingLabel(hintA->Packing), lightMapB.FileName,
                                    ParticleSheetPackingLabel(hintB->Packing)));
    const NameHint& hint = hintA ? *hintA : *hintB;
    const std::string_view named = hintA ? lightMapA.FileName : lightMapB.FileName;
    const bool rgba = hint.Packing == ParticleSheetPacking::RightTopBackRgba;
    if (rgba && !lightMapA.UsesAlpha)
        return FitsNone(std::format("\"{}\" is named for {}, which keeps opacity in light map A's alpha, but \"{}\" "
                                    "stores no alpha; export light map A with its alpha, or pick the channels in the "
                                    "list",
                                    named, ParticleSheetPackingLabel(hint.Packing), lightMapA.FileName));
    if (!rgba && (lightMapA.UsesAlpha || lightMapB.UsesAlpha))
        return FitsNone(std::format("\"{}\" is named for {}, which stores no alpha, but \"{}\" stores one; pick "
                                    "{} in the Light Map Channels list when the alpha holds opacity",
                                    named, ParticleSheetPackingLabel(hint.Packing),
                                    lightMapA.UsesAlpha ? lightMapA.FileName : lightMapB.FileName,
                                    ParticleSheetPackingLabel(ParticleSheetPacking::RightTopBackRgba)));
    return Fits(hint.Packing, std::format("the name \"{}\" says {}", named, ParticleSheetPackingLabel(hint.Packing)));
}

// The packing the alpha gives when the names give none. Light map A is the map with alpha, when one has it.
ParticleSheetPackingDetection PackingFromAlpha(const ParticleSheetTextureEvidence& lightMapA)
{
    if (lightMapA.UsesAlpha)
        return Fits(ParticleSheetPacking::RightTopBackRgba,
                    std::format("\"{}\" keeps opacity in its alpha", lightMapA.FileName));
    return Fits(ParticleSheetPacking::SignedAxes,
                std::format("neither map stores an alpha; pick {} in the Light Map Channels list when the maps "
                            "hold it",
                            ParticleSheetPackingLabel(ParticleSheetPacking::TopLeftRightBottomBackFront)));
}

ParticleSheetTextureDetection NoRoles(std::string explanation)
{
    ParticleSheetTextureDetection result;
    result.Packing = FitsNone(std::move(explanation));
    return result;
}

// The light maps of two picked textures: the names tell them apart, else the one that stores alpha is map A,
// else the picked order holds.
ParticleSheetTextureDetection RolesOfTwo(std::span<const ParticleSheetTextureEvidence> textures)
{
    const std::optional<NameHint> first = HintOf(textures[0].FileName);
    const std::optional<NameHint> second = HintOf(textures[1].FileName);
    bool swap = false;
    if (first || second)
        swap = (first && first->Role == LightMapRole::B) || (second && second->Role == LightMapRole::A);
    else
        swap = !textures[0].UsesAlpha && textures[1].UsesAlpha;
    ParticleSheetTextureDetection result;
    result.LightMapA = swap ? 1 : 0;
    result.LightMapB = swap ? 0 : 1;
    return result;
}

// The light maps and the color texture of three picked textures: two names tell the light maps, the third
// texture is the color texture.
ParticleSheetTextureDetection RolesOfThree(std::span<const ParticleSheetTextureEvidence> textures)
{
    ParticleSheetTextureDetection result;
    for (int32 index = 0; index < 3; ++index)
    {
        const std::optional<NameHint> hint = HintOf(textures[static_cast<size_t>(index)].FileName);
        int32& slot = !hint ? result.Color : (hint->Role == LightMapRole::A ? result.LightMapA : result.LightMapB);
        if (slot >= 0)
            return NoRoles("the names do not tell the color texture from the two light maps; name the light maps for "
                           "their packing (for example Smoke_RTBA and Smoke_LBFE)");
        slot = index;
    }
    return result;
}

// The packing of light map A and light map B: the names decide first, then the alpha.
ParticleSheetPackingDetection DetectPacking(const ParticleSheetTextureEvidence& lightMapA,
                                            const ParticleSheetTextureEvidence& lightMapB)
{
    const std::optional<NameHint> hintA = HintOf(lightMapA.FileName);
    const std::optional<NameHint> hintB = HintOf(lightMapB.FileName);
    if (hintA || hintB)
        return PackingFromNames(lightMapA, hintA, lightMapB, hintB);
    return PackingFromAlpha(lightMapA);
}
} // namespace

ParticleSheetTextureDetection DetectParticleSheetTextures(std::span<const ParticleSheetTextureEvidence> textures)
{
    if (textures.size() != 2 && textures.size() != 3)
        return NoRoles("pick two light maps, or a color texture and two light maps");
    ParticleSheetTextureDetection result = textures.size() == 2 ? RolesOfTwo(textures) : RolesOfThree(textures);
    if (result.LightMapA < 0 || result.LightMapB < 0)
        return result;
    result.Packing = DetectPacking(textures[static_cast<size_t>(result.LightMapA)],
                                   textures[static_cast<size_t>(result.LightMapB)]);
    return result;
}

} // namespace GameEngine::Particles
