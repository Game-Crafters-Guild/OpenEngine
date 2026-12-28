#pragma once

#include "AssetCore/GUID.h"
#include "Types/StringId.h"
#include "Types/Types.h"

#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine {

// Forward-declared, not included: Assets/TextureCook.h drags in GameEngine::TextureFormat, which
// collides with GameEngine::Rendering::TextureFormat in the renderer's headers that include this one.
enum class TextureCookUsage : uint8;
struct TextureCookInputs;

// How a material slot reads an image. One texture cannot serve two of these: the color space or the
// channels differ. An image that a model's slots read in two ways has two textures.
enum class EmbeddedTextureClass : uint8
{
    Color,  // sRGB color
    Normal, // a tangent-space normal map
    Data,   // any other linear data
};
inline constexpr size_t kEmbeddedTextureClassCount = 3;

// What the slots of one model that read one embedded image as one class need of its cook, by an image
// file's rules: the usage that serves every slot (WidenTextureCookUsage), and coverage at the lowest
// cutoff of the Mask materials that read the image as opacity (MaskedTextureCoverageCutoff).
struct EmbeddedTextureUses
{
    TextureCookUsage Usage{}; // TextureCookUsage::Auto until a slot binds the image
    bool Linear = false;
    std::optional<float> CoverageCutoff;

    bool operator==(const EmbeddedTextureUses&) const = default;
};

// The uses of one image of a model, by EmbeddedTextureClass; none for a class that no slot reads.
using EmbeddedImageUses = std::array<std::optional<EmbeddedTextureUses>, kEmbeddedTextureClassCount>;

// The class of `slotName`. `linearData`: the slot reads data.
EmbeddedTextureClass EmbeddedTextureClassOfSlot(StringId slotName, bool linearData);

// The image index of a material's texture reference to its model ("__embedded:N", IsEmbeddedTextureRef). None
// when N is not an image index.
std::optional<uint32> EmbeddedImageIndex(std::string_view reference);

// Widens the uses of one class to serve one more slot of that class (EmbeddedTextureClassOfSlot). The
// result does not depend on the order of the slots. `maskCutoff`: the slot material's
// MaterialDocument::MaskCutoff. `extensionLower`: the image's encoding (".png").
void AddEmbeddedTextureUse(EmbeddedTextureUses& uses, StringId slotName, bool linearData,
                           std::optional<float> maskCutoff, const std::string& extensionLower);

// The cook inputs of an embedded image encoded as `extensionLower` with `uses`: the inputs that an
// image file with the same tags resolves (ResolveTextureCookInputs).
bool ResolveEmbeddedTextureCookInputs(const EmbeddedTextureUses& uses, const std::string& extensionLower,
                                      TextureCookInputs& inputs, std::string& error);

// The texture key of an embedded image: its content (asset packs embed one atlas into hundreds of models,
// which then share one texture and one cooked artifact) and its uses. `contentHash` is
// EmbeddedImage::ContentHash, `size` the image's byte count.
GUID EmbeddedTextureKey(uint64 contentHash, size_t size, const EmbeddedTextureUses& uses);

// The kModelEmbeddedTextureUsesMetaKey value of a packaged model: one line per image, in image order,
// with the uses of each class that a slot reads ("color;coverage=0.5,packed;linear"; empty for none).
// Parse returns false for a malformed value, and `images` is then empty.
std::string FormatModelEmbeddedTextureUses(std::span<const EmbeddedImageUses> images);
bool ParseModelEmbeddedTextureUses(std::string_view text, std::vector<EmbeddedImageUses>& images);

} // namespace GameEngine
