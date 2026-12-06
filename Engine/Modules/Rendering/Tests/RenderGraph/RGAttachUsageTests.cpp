// An attach of an image without the attachment's usage refuses its pass: one error names the pass, the
// image and the fix, and the graph declares nothing for the pass, so the pass is culled.

#include "LogCapture.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Tests/RenderGraph/RGTestDevice.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace GameEngine::Rendering;
using namespace GameEngine::Rendering::RenderGraph;
using GameEngine::Rendering::RenderGraph::Test::FramePools;
using GameEngine::Rendering::RenderGraph::Test::MakeHeadlessDevice;

namespace
{
TextureDesc TargetDesc(TextureUsage usage, TextureFormat format = TextureFormat::R16G16B16A16_FLOAT,
                       uint32_t samples = 1)
{
    TextureDesc d;
    d.width = 16;
    d.height = 16;
    d.format = static_cast<uint32_t>(format);
    d.sampleCount = samples;
    d.usage = static_cast<uint32_t>(usage);
    return d;
}

// The usage of a compute output that is not a render target.
const TextureUsage kStorageOnly = TextureUsage::UnorderedAccess | TextureUsage::ShaderResource;

size_t AttachmentsOf(const RGFrame& frame, RGPass pass)
{
    size_t count = 0;
    for (const RGAttachmentRec& a : frame.Attachments())
        count += a.Pass == pass.Id ? 1u : 0u;
    return count;
}

size_t AccessesOf(const RGFrame& frame, RGPass pass)
{
    size_t count = 0;
    for (const RGAccessRecord& a : frame.Graph().Accesses())
        count += a.Pass == pass.Id ? 1u : 0u;
    return count;
}

// Declares one pass in a fresh frame and expects it refused: one error that names the pass, `image` and
// `usage`, and nothing of the pass declared.
template <class SetupFn>
void ExpectRefused(IDevice& device, const char* image, const char* usage, SetupFn&& setup)
{
    FramePools pools(&device);
    RGFrame frame(&device, &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.BeginFrame(0);
    GameEngine::TestLog::ScopedUninitializedLoggerRestore loggerRestore;
    std::vector<std::string> log;
    RGPass pass{};
    {
        GameEngine::TestLog::ScopedLogCapture capture(&log, Logger::LogLevel::Error);
        pass = frame.AddPass("AU.Pass", 0, [&](RGPassBuilder& p) { setup(frame, p); }, [](RGContext&) {});
        Logger::Log::Flush();
    }
    ASSERT_EQ(log.size(), 1u);
    EXPECT_NE(log[0].find("AU.Pass"), std::string::npos) << log[0];
    EXPECT_NE(log[0].find(image), std::string::npos) << log[0];
    EXPECT_NE(log[0].find(usage), std::string::npos) << log[0];
    EXPECT_EQ(AttachmentsOf(frame, pass), 0u);
    EXPECT_EQ(AccessesOf(frame, pass), 0u);
}
} // namespace

#define RG_REQUIRE_DEVICE(dev)                                                                        \
    auto dev = MakeHeadlessDevice();                                                                   \
    if (!dev)                                                                                          \
    GTEST_SKIP() << "no headless device available"

// A refused slot below a kept slot would leave the color slots not dense, so the whole pass is refused:
// nothing of it is declared, its PreventCulling included, it is culled, and the frame records the others.
TEST(RGAttachUsage, ARefusedColorTargetRefusesThePassAndTheFrameExecutes)
{
    RG_REQUIRE_DEVICE(dev);
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.BeginFrame(0);
    const RGTexture storage = frame.CreateTexture("AU.StorageOutput", TargetDesc(kStorageOnly));
    const RGTexture second = frame.CreateTexture("AU.SecondTarget", TargetDesc(TextureUsage::RenderTarget));
    const RGTexture live = frame.CreateTexture("AU.LiveTarget", TargetDesc(TextureUsage::RenderTarget));

    GameEngine::TestLog::ScopedUninitializedLoggerRestore loggerRestore;
    std::vector<std::string> log;
    bool refusedRan = false;
    bool liveRan = false;
    RGPass refused{};
    {
        GameEngine::TestLog::ScopedLogCapture capture(&log, Logger::LogLevel::Error);
        refused = frame.AddPass(
            "AU.TwoTargets", 0,
            [&](RGPassBuilder& p)
            {
                p.PreventCulling();
                p.AttachColor(0, storage);
                p.AttachColor(1, second);
            },
            [&](RGContext&) { refusedRan = true; });
        frame.AddPass("AU.Live", 0, [&](RGPassBuilder& p) { p.AttachColor(0, live); },
                      [&](RGContext&) { liveRan = true; });
        Logger::Log::Flush();
    }

    ASSERT_EQ(log.size(), 1u) << "one error for the refused pass";
    EXPECT_NE(log[0].find("AU.TwoTargets"), std::string::npos) << log[0];
    EXPECT_NE(log[0].find("AU.StorageOutput"), std::string::npos) << log[0];
    EXPECT_NE(log[0].find("render-target usage"), std::string::npos) << log[0];
    // Checked before Execute: a kept slot 1 over a refused slot 0 stops the record step at its dense-slot assert.
    ASSERT_EQ(AttachmentsOf(frame, refused), 0u) << "the kept slot is not declared either";
    ASSERT_EQ(AccessesOf(frame, refused), 0u);

    frame.MarkOutput(second);
    frame.MarkOutput(live);
    frame.Execute();
    EXPECT_FALSE(refusedRan) << "the refused pass's execute step does not run";
    EXPECT_TRUE(liveRan);
    EXPECT_EQ(frame.Graph().CullReason(refused.Id), RGCullReason::NoConsumer);
}

// A texture created or pooled with the default TextureDesc states usage 0, and no backend can attach it.
// An outside import has no usage that the graph knows, so it attaches.
TEST(RGAttachUsage, AnImageThatStatesNoUsageIsRefusedAndAnOutsideImportAttaches)
{
    RG_REQUIRE_DEVICE(dev);
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.BeginFrame(0);
    const RGTexture unstated = frame.CreateTexture("AU.NoUsage", TargetDesc(TextureUsage::None));
    const RGTexture pooledUnstated = frame.ImportPersistentTexture("AU.PooledNoUsage", TargetDesc(TextureUsage::None));
    TextureDesc outsideDesc = TargetDesc(TextureUsage::RenderTarget);
    outsideDesc.debugName = "AU.OutsideImage";
    const TextureHandle outsideImage = dev->CreateTexture(outsideDesc);
    ASSERT_TRUE(outsideImage.IsValid());
    const RGTexture outside = frame.ImportExternalTexture("AU.Outside", outsideImage, ResourceState::Common);

    GameEngine::TestLog::ScopedUninitializedLoggerRestore loggerRestore;
    std::vector<std::string> log;
    RGPass refused{};
    RGPass pooledRefused{};
    RGPass accepted{};
    {
        GameEngine::TestLog::ScopedLogCapture capture(&log, Logger::LogLevel::Error);
        refused = frame.AddPass(
            "AU.DrawNoUsage", 0, [&](RGPassBuilder& p) { p.AttachColor(0, unstated); }, [](RGContext&) {});
        pooledRefused = frame.AddPass(
            "AU.DrawPooledNoUsage", 0, [&](RGPassBuilder& p) { p.AttachColor(0, pooledUnstated); }, [](RGContext&) {});
        accepted = frame.AddPass(
            "AU.DrawOutside", 0, [&](RGPassBuilder& p) { p.AttachColor(0, outside); }, [](RGContext&) {});
        Logger::Log::Flush();
    }

    ASSERT_EQ(log.size(), 2u) << "one error for each image with no usage, none for the outside import";
    EXPECT_NE(log[0].find("AU.NoUsage"), std::string::npos) << log[0];
    EXPECT_NE(log[1].find("AU.PooledNoUsage"), std::string::npos) << log[1];
    EXPECT_EQ(AttachmentsOf(frame, refused), 0u);
    EXPECT_EQ(AttachmentsOf(frame, pooledRefused), 0u);
    EXPECT_EQ(AttachmentsOf(frame, accepted), 1u);
    dev->DestroyTexture(outsideImage);
}

// Both images of a color resolve are attachments of the render pass, so each needs RenderTarget usage.
TEST(RGAttachUsage, AColorResolveIsRefusedWhenEitherImageLacksRenderTargetUsage)
{
    RG_REQUIRE_DEVICE(dev);
    const TextureFormat format = TextureFormat::R16G16B16A16_FLOAT;
    ExpectRefused(*dev, "AU.StorageMsaa", "render-target usage",
                  [&](RGFrame& frame, RGPassBuilder& p)
                  {
                      p.AttachColorResolve(0, frame.CreateTexture("AU.StorageMsaa", TargetDesc(kStorageOnly, format, 4)),
                                           frame.CreateTexture("AU.Resolve", TargetDesc(TextureUsage::RenderTarget)));
                  });
    ExpectRefused(*dev, "AU.StorageResolve", "render-target usage",
                  [&](RGFrame& frame, RGPassBuilder& p)
                  {
                      p.AttachColorResolve(0,
                                           frame.CreateTexture("AU.Msaa", TargetDesc(TextureUsage::RenderTarget, format, 4)),
                                           frame.CreateTexture("AU.StorageResolve", TargetDesc(kStorageOnly)));
                  });
}

// A depth target needs DepthStencil usage; a depth image made only to be sampled cannot be attached.
TEST(RGAttachUsage, ADepthTargetWithoutDepthStencilUsageIsRefused)
{
    RG_REQUIRE_DEVICE(dev);
    ExpectRefused(*dev, "AU.SampledDepth", "depth-stencil usage",
                  [&](RGFrame& frame, RGPassBuilder& p)
                  {
                      p.AttachDepth(frame.CreateTexture("AU.SampledDepth",
                                                        TargetDesc(TextureUsage::ShaderResource, TextureFormat::D32_FLOAT)),
                                    {}, RGDepthAccess::ReadOnly);
                  });
}

// Both images of a depth resolve are depth attachments of the render pass, so each needs DepthStencil usage.
TEST(RGAttachUsage, ADepthResolveIsRefusedWhenEitherImageLacksDepthStencilUsage)
{
    RG_REQUIRE_DEVICE(dev);
    const TextureFormat depth = TextureFormat::D32_FLOAT;
    ExpectRefused(*dev, "AU.SampledDepthMsaa", "depth-stencil usage",
                  [&](RGFrame& frame, RGPassBuilder& p)
                  {
                      p.AttachDepthResolve(
                          frame.CreateTexture("AU.SampledDepthMsaa", TargetDesc(TextureUsage::ShaderResource, depth, 4)),
                          frame.CreateTexture("AU.DepthResolve", TargetDesc(TextureUsage::DepthStencil, depth)));
                  });
    ExpectRefused(*dev, "AU.SampledDepthResolve", "depth-stencil usage",
                  [&](RGFrame& frame, RGPassBuilder& p)
                  {
                      p.AttachDepthResolve(
                          frame.CreateTexture("AU.DepthMsaa", TargetDesc(TextureUsage::DepthStencil, depth, 4)),
                          frame.CreateTexture("AU.SampledDepthResolve", TargetDesc(TextureUsage::ShaderResource, depth)));
                  });
}
