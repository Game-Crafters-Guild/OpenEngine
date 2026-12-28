#include "Engine/Rendering/ShadowMinMaxPyramid.h"
#include "Engine/Rendering/RenderServices.h"

#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "SharedHeadlessDevice.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>

#include <gtest/gtest.h>

using namespace GameEngine::Engine::Renderer;

namespace
{
// Full-resolution texels one texel of `level` covers.
float Footprint(uint32_t level)
{
    return static_cast<float>(1u << (ShadowMinMaxPyramid::kBaseDownshift + level));
}

// Offset of the block member called `name`, or ~0u when it has none.
uint32_t MemberOffset(const GameEngine::Rendering::BlockLayout& block, const char* name)
{
    for (const GameEngine::Rendering::Member& member : block.Members)
    {
        if (member.Name == name)
            return member.Offset;
    }
    return ~0u;
}
} // namespace

// The pyramid's top level must cover the PCSS lit proof's query (the widest
// kernel plus the query margin), or the proof answers "no bound" and the lit exit
// never fires. A 60-texel kernel (a wide Max Penumbra over a fine cascade) still
// gets a level that covers it.
TEST(ShadowMinMaxPyramid, LevelsCoverTheWidestKernelQuery)
{
    constexpr uint32_t kBase = 512u; // a 2048 shadow map
    for (const float kernel : {1.0f, 10.0f, 30.0f, 60.0f, 120.0f})
    {
        SCOPED_TRACE(::testing::Message() << "kernel " << kernel << " texels");
        const float query = kernel + ShadowMinMaxPyramid::kQueryMarginTexels;
        const uint32_t levels = ShadowMinMaxPyramid::LevelsForQuery(kBase, query);
        ASSERT_GE(levels, 1u);
        EXPECT_GE(Footprint(levels - 1u), query) << "the top level covers the query";
        if (levels > 1u)
        {
            EXPECT_LT(Footprint(levels - 2u), query) << "no level beyond the first that covers it";
        }
    }
    EXPECT_EQ(ShadowMinMaxPyramid::LevelsForQuery(kBase, 61.5f), 5u);
    // Never past the base level's own mip chain (512 -> 10 levels).
    EXPECT_EQ(ShadowMinMaxPyramid::LevelsForQuery(kBase, 1.0e6f), 10u);
    EXPECT_EQ(ShadowMinMaxPyramid::LevelsForQuery(0u, 10.0f), 0u);
}

// The C++ mirror and shadow_minmax_reduce.comp's push block agree on every
// backend: each member sits at the same offset, the block ends where the
// struct does (the engine pushes sizeof), and that end is a multiple of the
// block's largest alignment (ivec2: 8), the size the MSL struct rounds up to.
// A 20-byte push against Metal's 24-byte struct aborts the dispatch under the
// Metal API validation layer.
TEST(ShadowMinMaxPyramid, PushConstantsMatchTheShaderBlockOnEveryBackend)
{
    using PushConstants = ShadowMinMaxPyramid::PushConstants;
    namespace R = GameEngine::Rendering;
    R::ShaderPackage pkg{};
    std::string err;
    ASSERT_TRUE(R::LoadShaderPkg("Shaders/shadow_minmax_reduce.shaderpkg", R::ShaderSourceKind::SpirV, pkg, &err))
        << err;
    ASSERT_EQ(pkg.meta.PushConstants.size(), 1u);
    const R::BlockLayout& block = pkg.meta.PushConstants[0].Block;

    uint32_t end = 0;
    for (const R::Member& member : block.Members)
        end = std::max(end, member.Offset + member.Size);
    EXPECT_EQ(end, sizeof(PushConstants)) << "the engine pushes sizeof(PushConstants)";
    constexpr size_t kLargestAlignment = 2 * sizeof(int32_t); // ivec2 dstSize
    EXPECT_EQ(sizeof(PushConstants) % kLargestAlignment, 0u);

    EXPECT_EQ(MemberOffset(block, "dstSize"), offsetof(PushConstants, DstSize));
    EXPECT_EQ(MemberOffset(block, "layerCount"), offsetof(PushConstants, LayerCount));
    EXPECT_EQ(MemberOffset(block, "srcLevel"), offsetof(PushConstants, SrcLevel));
    EXPECT_EQ(MemberOffset(block, "mode"), offsetof(PushConstants, Mode));
    EXPECT_EQ(MemberOffset(block, "layerIndices"), offsetof(PushConstants, LayerIndices));
}

namespace GameEngine::Engine::Renderer
{
struct ShadowMinMaxPyramidTestAccess
{
    using CacheKey = ShadowMinMaxPyramid::CacheKey;

    static uint32_t ReductionMask(uint32_t updates, bool needsFreshInit,
                                  const CacheKey& previous, const CacheKey& current,
                                  uint32_t completedLevels)
    {
        return ShadowMinMaxPyramid::ReductionMask({updates}, needsFreshInit, previous, current, completedLevels);
    }
};
} // namespace GameEngine::Engine::Renderer

TEST(ShadowMinMaxPyramid, ReductionMaskHonorsEveryInvalidationGuard)
{
    using TestAccess = GameEngine::Engine::Renderer::ShadowMinMaxPyramidTestAccess;
    using Key = TestAccess::CacheKey;
    using Tex = GameEngine::Rendering::TextureHandle;

    const Key base{Tex{10u}, Tex{20u}, 512u, 3u, 4u};
    constexpr uint32_t all = 0b1111u;
    for (uint32_t mask = 0u; mask <= all; ++mask)
        EXPECT_EQ(TestAccess::ReductionMask(mask, false, base, base, 3u), mask);
    EXPECT_EQ(TestAccess::ReductionMask(~0u, false, base, base, 3u), all);
    EXPECT_EQ(TestAccess::ReductionMask(1u, true, base, base, 3u), all);
    EXPECT_EQ(TestAccess::ReductionMask(1u, false, Key{}, base, 3u), all);
    EXPECT_EQ(TestAccess::ReductionMask(1u, false, base, base, 2u), all);

    Key diffSource = base;
    diffSource.SourcePhysical = Tex{11u};
    EXPECT_EQ(TestAccess::ReductionMask(1u, false, base, diffSource, 3u), all);

    Key diffPyramid = base;
    diffPyramid.PyramidPhysical = Tex{21u};
    EXPECT_EQ(TestAccess::ReductionMask(1u, false, base, diffPyramid, 3u), all);

    Key diffExtent = base;
    diffExtent.BaseExtent = 256u;
    EXPECT_EQ(TestAccess::ReductionMask(1u, false, base, diffExtent, 3u), all);

    Key diffLevels = base;
    diffLevels.Levels = 4u;
    EXPECT_EQ(TestAccess::ReductionMask(1u, false, base, diffLevels, 4u), all);

    Key diffLayers = base;
    diffLayers.Layers = 2u;
    EXPECT_EQ(TestAccess::ReductionMask(1u, false, base, diffLayers, 3u), 0b11u);
}

TEST(ShadowMinMaxPyramid, DeclareReusesCachedPyramidWhenCascadesAreUnchanged)
{
    namespace R = GameEngine::Rendering;
    namespace RG = GameEngine::Rendering::RenderGraph;

    R::DeviceDesc desc{};
#if defined(__APPLE__)
    desc.preferredAPI = R::GraphicsAPI::Metal;
#else
    desc.preferredAPI = R::GraphicsAPI::Vulkan;
#endif
    desc.enableDebugLayer = false;
    desc.enableDynamicRendering = true;
    auto device = CreateTestDevice(desc);
    if (!device)
        GTEST_SKIP() << "No headless GPU device available";

    {
        RenderServices rs;
        ASSERT_TRUE(rs.Initialize(device.get()));
        RG::RGResourcePool persistent(device.get());
        RG::RGTransientPool transient(device.get());
        RG::RGUploadRing ring(device.get(), 2u, 65536u);
        RG::RGFrame frame(device.get(), &persistent, &transient, &ring);

        R::TextureDesc depthDesc{};
        depthDesc.width = 256u;
        depthDesc.height = 256u;
        depthDesc.arrayLayers = 4u;
        depthDesc.mipLevels = 1u;
        depthDesc.sampleCount = 1u;
        depthDesc.format = static_cast<uint32_t>(R::TextureFormat::D32_FLOAT);
        depthDesc.usage = static_cast<uint32_t>(R::TextureUsage::DepthStencil | R::TextureUsage::ShaderResource);
        depthDesc.flags = R::TextureCreateFlags::ForceArrayView;
        depthDesc.debugName = "TestCascadeDepth";

        ShadowMinMaxPyramid pyramid;
        constexpr R::ViewId kView = 5u;

        // Frame 1: fresh persistent pyramid must declare and execute all level passes.
        frame.BeginFrame(1u);
        RG::RGTexture depth1 = frame.ImportPersistentTexture("TestCascadeDepth", depthDesc);
        RG::RGTexture pyr1 = pyramid.Declare(frame, rs, kView, depth1, 256u, 4u, 14.0f, true, {});
        ASSERT_TRUE(pyr1.IsValid());
        const uint32_t expectedLevels = static_cast<uint32_t>(pyramid.StateFor(kView, frame).Levels);
        const R::TextureHandle firstPhysical = pyramid.StateFor(kView, frame).Physical;
        ASSERT_GE(expectedLevels, 2u);
        ASSERT_TRUE(firstPhysical.IsValid());
        EXPECT_EQ(frame.Graph().PassCount(), expectedLevels);
        frame.MarkOutput(pyr1);
        frame.Execute();
        device->WaitForIdle();

        // Frame 2: cascades unchanged -> 0 reduction passes declared, pyramid handle & state kept valid.
        frame.BeginFrame(2u);
        RG::RGTexture depth2 = frame.ImportPersistentTexture("TestCascadeDepth", depthDesc);
        RG::RGTexture pyr2 = pyramid.Declare(frame, rs, kView, depth2, 256u, 4u, 14.0f, true, {0u});
        ASSERT_TRUE(pyr2.IsValid());
        EXPECT_EQ(pyramid.StateFor(kView, frame).Levels, static_cast<int>(expectedLevels));
        EXPECT_EQ(pyramid.StateFor(kView, frame).Physical, firstPhysical);
        EXPECT_EQ(frame.Graph().PassCount(), 0u);
        frame.DiscardRecordedPasses();

        // Frame 3: only the last cascade updated -> all level passes declared again.
        frame.BeginFrame(3u);
        RG::RGTexture depth3 = frame.ImportPersistentTexture("TestCascadeDepth", depthDesc);
        RG::RGTexture pyr3 = pyramid.Declare(frame, rs, kView, depth3, 256u, 4u, 14.0f, true, {0b1000u});
        ASSERT_TRUE(pyr3.IsValid());
        EXPECT_EQ(frame.Graph().PassCount(), expectedLevels);
        // Abandon frame 3 without executing -> frame 4 must NOT reuse stale pyramid even with an empty update mask.
        frame.DiscardRecordedPasses();

        frame.BeginFrame(4u);
        RG::RGTexture depth4 = frame.ImportPersistentTexture("TestCascadeDepth", depthDesc);
        RG::RGTexture pyr4 = pyramid.Declare(frame, rs, kView, depth4, 256u, 4u, 14.0f, true, {0u});
        ASSERT_TRUE(pyr4.IsValid());
        EXPECT_EQ(frame.Graph().PassCount(), expectedLevels);
        frame.DiscardRecordedPasses();

        rs.Shutdown();
    }
    device->Shutdown();
}
