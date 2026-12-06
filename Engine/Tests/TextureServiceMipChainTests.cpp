// TextureService::CreateTextureFromMips takes a mip chain from memory: each level halves the extent of the
// level above and holds the tight payload of its extent. A chain that breaks that contract is refused with its
// cause before the service asks a device for anything; a whole chain becomes one texture.
#include <gtest/gtest.h>

#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/TextureService.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/DeviceFormatting.h"
#include "Rendering/Core/RendererProfile.h"
#include "Rendering/Utils/TextureUploadHelpers.h"
#include "TestDeviceHelper.h"

#include <cstdint>
#include <format>
#include <string>
#include <vector>

using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Rendering;

namespace
{

constexpr TextureFormat kFormat = TextureFormat::BC7_UNORM;
// A 16 x 16 texture: levels of 16, 8, 4, 2 and 1 texels.
constexpr uint32_t kSide = 16;
constexpr size_t kLevelCount = 5;

// The level bytes of a whole BC7 chain of a kSide x kSide texture, and the chain's entries.
struct MipChain
{
    std::vector<std::vector<uint8_t>> Bytes;
    std::vector<TextureMipUploadEntry> Levels;

    MipChain()
    {
        for (uint32_t level = 0; level < kLevelCount; ++level)
        {
            const uint32_t side = kSide >> level;
            const TightCopyRows rows = ComputeTightCopyRows(kFormat, side, side);
            Bytes.emplace_back(rows.RowBytes * rows.RowCount, uint8_t(0));
        }
        for (uint32_t level = 0; level < kLevelCount; ++level)
            Levels.push_back({Bytes[level].data(), Bytes[level].size(), kSide >> level, kSide >> level});
    }
};

// What CreateTextureFromMips says for `levels` in `format`, on a service with no device.
std::string RefusalOf(const std::vector<TextureMipUploadEntry>& levels, TextureFormat format = kFormat)
{
    TextureService textures;
    std::string refusal;
    const TextureHandle texture = textures.CreateTextureFromMips(format, levels, "MipChainTest", refusal);
    EXPECT_FALSE(texture.IsValid());
    return refusal;
}

// Every way a chain can break the contract is refused with its cause and its fix, before any device call: the
// service in this test has no device, so a device refusal would name that instead.
TEST(TextureServiceMipChain, AChainThatBreaksTheContractIsRefusedWithItsCause)
{
    EXPECT_EQ(RefusalOf({}), "it has no levels; pass level 0 and each smaller level after it");

    MipChain noHeight;
    noHeight.Levels[0].Height = 0;
    EXPECT_EQ(RefusalOf(noHeight.Levels),
              std::format("level 0 is {} x 0 texels; give level 0 the extent of the texture", kSide));

    MipChain tooMany;
    tooMany.Levels.push_back(tooMany.Levels.back());
    EXPECT_EQ(RefusalOf(tooMany.Levels),
              "it has 6 levels, and a 16 x 16 texture has at most 5; drop the levels after the 1 x 1 level");

    MipChain wrongExtent;
    wrongExtent.Levels[1].Width = kSide;
    EXPECT_EQ(RefusalOf(wrongExtent.Levels), "level 1 is 16 x 8 texels, and level 1 of a 16 x 16 texture is 8 x 8; "
                                             "give each level half the extent of the level above");

    MipChain wrongHeight;
    wrongHeight.Levels[1].Height = kSide;
    EXPECT_EQ(RefusalOf(wrongHeight.Levels),
              std::format("level 1 is {0} x {1} texels, and level 1 of a {1} x {1} texture is {0} x {0}; give each "
                          "level half the extent of the level above",
                          kSide >> 1, kSide));

    MipChain shortLevel;
    shortLevel.Levels[1].SizeBytes -= BytesPerBlock(kFormat);
    EXPECT_EQ(RefusalOf(shortLevel.Levels), "level 1 holds 48 bytes, and a BC7_UNORM level of 8 x 8 texels holds 64; "
                                            "pass the tightly packed bytes of each level");

    const MipChain chain;
    EXPECT_EQ(RefusalOf(chain.Levels, TextureFormat::Unknown),
              std::format("the format {} has no size per texel; pass a color or block-compressed format",
                          ToString(TextureFormat::Unknown)));
}

// A whole chain becomes one texture, with no refusal.
TEST(TextureServiceMipChain, AWholeChainBecomesOneTexture)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    if (!device->GetCapabilities().supportsTextureCompressionBC)
    {
        device->Shutdown();
        GTEST_SKIP() << "the device has no BC support, and the chain is BC7";
    }
    MaterialRegistry registry;
    TextureService textures;
    ASSERT_TRUE(textures.Initialize(device.get(), registry, RendererProfile::FromCapabilities(device->GetCapabilities())));

    const MipChain chain;
    std::string refusal;
    const TextureHandle texture = textures.CreateTextureFromMips(kFormat, chain.Levels, "MipChainTest", refusal);
    EXPECT_TRUE(texture.IsValid()) << refusal;
    EXPECT_TRUE(refusal.empty()) << refusal;

    device->WaitForIdle();
    if (texture.IsValid())
        device->DestroyTexture(texture);
    textures.Shutdown();
    device->Shutdown();
}

} // namespace
