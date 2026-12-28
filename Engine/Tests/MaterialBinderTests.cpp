// Tests for the MaterialBinder service. Exercises the name-driven set
// resolution against three sources (DrawBindings, PassResources, Material),
// the bindless texture short-circuit, and the BeginPass / EndPass /
// OnBeginFrame lifecycle against a real Vulkan device — no production callers
// are wired yet, so we validate via direct API calls.

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include "AssetCore/GUID.h"
#include "Engine/Rendering/DepthDrawRecorder.h"
#include "Engine/Rendering/DrawBindings.h"
#include "Engine/Rendering/FrameSlotKeywords.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialBinder.h"
#include "Engine/Rendering/PassBindingContext.h"
#include "Engine/Rendering/PerFrameWritePool.h"
#include "Engine/Rendering/RenderServices.h"
#include "Memory/AllocationCountScope.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGWindowFrame.h"
#include "Rendering/Materials/MaterialBuilder.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"
#include "Types/StringId.h"

#include "EngineLogCapture.h"
#include "SharedHeadlessDevice.h"

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;

namespace
{

// Helper: allocate a host-visible buffer with the given usage. Tests just
// need a valid handle for descriptor writes — no draw is actually issued.
BufferHandle MakeTestBuffer(IDevice& dev, size_t size, BufferUsage usage)
{
    BufferDesc desc{};
    desc.size        = size;
    desc.usage       = static_cast<uint32_t>(usage);
    desc.memoryUsage = BufferMemoryUsage::Upload;
    desc.debugName   = "MaterialBinderTests.Buffer";
    return dev.CreateBuffer(desc);
}

// Build a synthetic ShaderMeta declaring set 2 with two SSBO bindings —
// mirrors terrain's PatchSSBO + ParamsSSBO shape.
std::shared_ptr<ShaderMeta> MakeTerrainStyleMeta()
{
    auto meta = std::make_shared<ShaderMeta>();
    DescriptorSetMeta s{};
    s.Set = 2;

    DescriptorBindingMeta b0{};
    b0.Binding = 0;
    b0.Name = "PatchSSBO";
    b0.Type = ShaderMetaBindingType::kStorageBuffer;
    b0.Count = 1;
    b0.StagesMask = (1u << 0) | (1u << 1);
    s.Bindings.push_back(b0);

    DescriptorBindingMeta b1{};
    b1.Binding = 1;
    b1.Name = "ParamsSSBO";
    b1.Type = ShaderMetaBindingType::kStorageBuffer;
    b1.Count = 1;
    b1.StagesMask = (1u << 0) | (1u << 1);
    s.Bindings.push_back(b1);

    meta->Sets.push_back(s);
    return meta;
}

// Synthesize an empty PassBindingContext suitable for hermetic tests of
// BuildSetForBinding. The cmd / pass pointers stay null — BuildSetForBinding
// doesn't need them.
PassBindingContext MakeEmptyPassContext()
{
    PassBindingContext pass{};
    pass.View          = 0;
    pass.FrameSlot     = 0;
    pass.Samples       = 1;
    return pass;
}

} // namespace

// -- Test ---------------------------------------------------------------------
// BuildSetForBinding reads the material's reflected ShaderMeta. Terrain-style
// set 2 (PatchSSBO + ParamsSSBO) with matching named DrawBindings builds a set;
// an index the meta does not declare returns an invalid handle. Two successive
// calls produce two distinct transient sets (per-draw scope, no cache), and the
// binder still builds after OnBeginFrame clears its transient caches.

TEST(MaterialBinderTests, BuildSetForBinding_PerDrawScopeIsUncached)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    Material mat = Material::TestFactory::Create(GUID::Generate(), "Terrain", 16u);
    Material::TestFactory::SetShaderMeta(mat, MakeTerrainStyleMeta());

    auto patchBuf  = MakeTestBuffer(*device, 1024, BufferUsage::Storage);
    auto paramsBuf = MakeTestBuffer(*device, 256,  BufferUsage::Storage);
    DrawBindings::BufferEntry bufs[] = {
        {HashStringId("PatchSSBO"),  patchBuf,  0, 1024},
        {HashStringId("ParamsSSBO"), paramsBuf, 0, 256},
    };
    DrawBindings draw{};
    draw.Buffers = bufs;

    auto& binder = rs.Materials().Binder();
    auto pass = MakeEmptyPassContext();
    auto setN1 = binder.BuildSetForBinding(pass, mat, 2, draw);
    ASSERT_TRUE(setN1.IsValid());

    auto setN2 = binder.BuildSetForBinding(pass, mat, 2, draw);
    ASSERT_TRUE(setN2.IsValid());
    EXPECT_NE(setN1, setN2)
        << "Per-draw scope allocates per-call — no cross-draw cache";

    EXPECT_FALSE(binder.BuildSetForBinding(pass, mat, 3, draw).IsValid())
        << "a set index the meta does not declare must not build";

    binder.OnBeginFrame();
    EXPECT_TRUE(binder.BuildSetForBinding(pass, mat, 2, draw).IsValid())
        << "the binder must still build after OnBeginFrame";

    device->DestroyBuffer(patchBuf);
    device->DestroyBuffer(paramsBuf);
    rs.Shutdown();
    device->Shutdown();
}

// -- Test ---------------------------------------------------------------------
// Bindless materials short-circuit: a shader declaring the engine's bindless
// texture set shape (single CombinedImageSampler array named
// ge_BindlessTextures) returns the global bindless descriptor set directly.

TEST(MaterialBinderTests, BindlessTextureSet_ShortCircuitsToGlobalSet)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    if (!rs.Textures().IsBindlessEnabled())
        GTEST_SKIP() << "Device does not support bindless";

    const auto globalBindless = rs.Textures().BindlessTextureSet();
    ASSERT_TRUE(globalBindless.IsValid());

    // Craft a shader meta where set=1 is the bindless texture array — the
    // canonical shape declared in shadow_sampling.glsl /
    // adapter_forward.glsl.
    auto meta = std::make_shared<ShaderMeta>();
    DescriptorSetMeta s{};
    s.Set = 1;
    DescriptorBindingMeta b{};
    b.Binding    = 0;
    b.Name       = "ge_BindlessTextures";
    b.Type       = ShaderMetaBindingType::kCombinedImageSampler;
    b.Count      = 1; // SPIR-V reflection reports unsized sampler arrays as 1.
    b.StagesMask = (1u << 0) | (1u << 1);
    s.Bindings.push_back(b);
    meta->Sets.push_back(s);

    Material mat = Material::TestFactory::Create(GUID::Generate(), "Bindless", 16u);
    Material::TestFactory::SetShaderMeta(mat, meta);
    // The short-circuit is driven by the set's class (DescriptorSetClass) +
    // TextureService::IsBindlessEnabled, not by any material variant keyword.

    auto& binder = rs.Materials().Binder();
    auto pass = MakeEmptyPassContext();
    DrawBindings draw{};

    auto h = binder.BuildSetForBinding(pass, mat, 1, draw);
    EXPECT_EQ(h, globalBindless)
        << "Bindless texture set must short-circuit to the engine's global set";

    // A finalized set carries its class, so a bind reads no binding name: another name changes nothing.
    FinalizeSetLayout(meta->Sets[0]);
    meta->Sets[0].Bindings[0].Name = "NoTextureSetOfTheEngine";
    EXPECT_EQ(binder.BuildSetForBinding(pass, mat, 1, draw), globalBindless)
        << "a bind of a finalized set must not compare the names of its bindings";

    rs.Shutdown();
    device->Shutdown();
}

// -- Test ---------------------------------------------------------------------
// The compatibility profile's texture set (binding 0 named ge_MaterialTextures0) binds the set that TextureService
// holds for the material. The binder builds none from the reflected bindings.

TEST(MaterialBinderTests, MaterialTextureSet_BindsTheSetOfTheMaterial)
{
    DeviceDesc desc{};
    desc.preferredAPI                  = GraphicsAPI::Vulkan;
    desc.enableDynamicRendering        = true;
    desc.forceDisableBindlessResources = true;
    auto device = CreateTestDevice(desc);
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));
    ASSERT_FALSE(rs.Textures().IsBindlessEnabled());

    auto meta = std::make_shared<ShaderMeta>();
    DescriptorSetMeta s{};
    s.Set = 1;
    DescriptorBindingMeta b{};
    b.Binding    = 0;
    b.Name       = "ge_MaterialTextures0";
    b.Type       = ShaderMetaBindingType::kSampledImage;
    b.StagesMask = ShaderMetaStage::kFragment;
    s.Bindings.push_back(b);
    FinalizeSetLayout(s);
    meta->Sets.push_back(s);

    Material mat = Material::TestFactory::Create(GUID::Generate(), "Compat", 16u);
    Material::TestFactory::SetShaderMeta(mat, meta);

    const auto materialSet = rs.Textures().MaterialTextureSet(mat);
    ASSERT_TRUE(materialSet.IsValid());
    auto pass = MakeEmptyPassContext();
    EXPECT_EQ(rs.Materials().Binder().BuildSetForBinding(pass, mat, 1, DrawBindings{}), materialSet);

    rs.Shutdown();
    device->Shutdown();
}

// -- Test ---------------------------------------------------------------------
// FinalizeSetLayout stores which texture set of the engine a reflected set stands for: binding 0 decides, by its
// name and its image type, at any place in the list.

TEST(MaterialBinderTests, FinalizeSetLayoutStoresTheClassOfTheSet)
{
    struct Case
    {
        std::vector<DescriptorBindingMeta> Bindings;
        DescriptorSetClass Expected;
    };
    const auto binding = [](uint32_t index, const char* name, uint32_t type) {
        DescriptorBindingMeta meta{};
        meta.Binding = index;
        meta.Name = name;
        meta.Type = type;
        return meta;
    };
    using namespace ShaderMetaBindingType;
    const Case cases[] = {
        {{binding(0, "ge_BindlessTextures", kSampledImage)}, DescriptorSetClass::BindlessTextures},
        {{binding(0, "ge_BindlessTextures", kCombinedImageSampler)}, DescriptorSetClass::BindlessTextures},
        {{binding(1, "ge_BindlessSamplers", kSampler), binding(0, "ge_BindlessTextures", kSampledImage)},
         DescriptorSetClass::BindlessTextures},
        {{binding(0, "ge_MaterialTextures0", kSampledImage), binding(64, "ge_MaterialSampler0", kSampler)},
         DescriptorSetClass::MaterialTextures},
        {{binding(1, "ge_BindlessTextures", kSampledImage)}, DescriptorSetClass::Reflected},
        {{binding(0, "ge_BindlessTextures", kStorageBuffer)}, DescriptorSetClass::Reflected},
        {{binding(0, "Cam", kUniformBuffer), binding(1, "ShadowMap", kSampledImage)}, DescriptorSetClass::Reflected},
    };
    for (const Case& expected : cases)
    {
        DescriptorSetMeta set{};
        set.Bindings = expected.Bindings;
        FinalizeSetLayout(set);
        EXPECT_EQ(set.Class, expected.Expected)
            << set.Bindings[0].Name << " at binding " << set.Bindings[0].Binding << ", type " << set.Bindings[0].Type;
    }
}

// -- Test ---------------------------------------------------------------------
// Source priority: DrawBindings outranks PassResources when both have an
// entry under the same name. The set's scope escalates to PerDraw.

TEST(MaterialBinderTests, NameDriven_DrawBindingsShadowsPassResources)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    auto meta = std::make_shared<ShaderMeta>();
    DescriptorSetMeta s{};
    s.Set = 2;
    DescriptorBindingMeta b{};
    b.Binding    = 0;
    b.Name       = "Shared";
    b.Type       = ShaderMetaBindingType::kStorageBuffer;
    b.Count      = 1;
    b.StagesMask = (1u << 0);
    s.Bindings.push_back(b);
    meta->Sets.push_back(s);

    Material mat = Material::TestFactory::Create(GUID::Generate(), "Shadow", 16u);
    Material::TestFactory::SetShaderMeta(mat, meta);

    auto passBuf = MakeTestBuffer(*device, 256, BufferUsage::Storage);
    auto drawBuf = MakeTestBuffer(*device, 256, BufferUsage::Storage);
    ASSERT_TRUE(passBuf.IsValid());
    ASSERT_TRUE(drawBuf.IsValid());

    auto pass = MakeEmptyPassContext();
    pass.PassResources.Buffers.PushBack({HashStringId("Shared"), passBuf, 0, 0});

    DrawBindings::BufferEntry bufs[] = {{HashStringId("Shared"), drawBuf, 0, 256}};
    DrawBindings draw{};
    draw.Buffers = bufs;

    auto& binder = rs.Materials().Binder();

    auto h1 = binder.BuildSetForBinding(pass, mat, 2, draw);
    ASSERT_TRUE(h1.IsValid());

    // Per-draw scope -> a second call must allocate a fresh handle, proving
    // the classifier saw the DrawBindings entry and did NOT fall back to
    // PassResources (which would have cached).
    auto h2 = binder.BuildSetForBinding(pass, mat, 2, draw);
    ASSERT_TRUE(h2.IsValid());
    EXPECT_NE(h1, h2)
        << "DrawBindings hit must classify as per-draw (uncached), not per-pass";

    device->DestroyBuffer(passBuf);
    device->DestroyBuffer(drawBuf);
    rs.Shutdown();
    device->Shutdown();
}

namespace
{
// A depth pass of `type` at `slice`, as its recorder declares it.
DepthOnlyPassParamsRG DepthPassParams(DepthPassType type, uint32_t slice)
{
    DepthOnlyPassParamsRG params{};
    params.PassType = type;
    params.SliceIndex = slice;
    return params;
}

// The set-3 per-pass set of a depth pass that binds `cam` as "Cam", keyed as RecordDepthOnlyPass keys it.
DescriptorSetHandle BuildDepthPassCamSet(MaterialBinder& binder, const Material& material, DepthPassType type,
                                         uint32_t slice, BufferHandle cam)
{
    auto pass = MakeEmptyPassContext();
    pass.PassInstanceIndex = DepthPassInstanceIndex(DepthPassParams(type, slice));
    pass.PassResources.Buffers.PushBack({HashStringId("Cam"), cam, 0, 0});
    return binder.BuildSetForBinding(pass, material, 3, DrawBindings{});
}
} // namespace

// -- Test ---------------------------------------------------------------------
// The per-pass cache keys on PassInstanceIndex. Depth passes of one view that bind their own "Cam" buffer must
// not share a set, or one draws with another's camera: cascade 1 with cascade 0's, cascade 0 with the prepass's
// (two types at one slice), the second spot shadow pass with the first one's.
TEST(MaterialBinderTests, PerPassCache_DistinguishesByInstanceIndex)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    // Single-binding "Cam" UBO at set 3 — classified as per-pass since the only
    // source is PassResources (no DrawBindings, no Material UBO).
    auto meta = std::make_shared<ShaderMeta>();
    DescriptorSetMeta s{};
    s.Set = 3;
    DescriptorBindingMeta b{};
    b.Binding    = 0;
    b.Name       = "Cam";
    b.Type       = ShaderMetaBindingType::kUniformBuffer;
    b.Count      = 1;
    b.StagesMask = (1u << 0);
    s.Bindings.push_back(b);
    meta->Sets.push_back(s);

    Material mat = Material::TestFactory::Create(GUID::Generate(), "CamCascades", 16u);
    Material::TestFactory::SetShaderMeta(mat, meta);

    const BufferHandle camPrepass = MakeTestBuffer(*device, 256, BufferUsage::Uniform);
    const BufferHandle camCascade0 = MakeTestBuffer(*device, 256, BufferUsage::Uniform);
    const BufferHandle camCascade1 = MakeTestBuffer(*device, 256, BufferUsage::Uniform);
    const BufferHandle camSpotA = MakeTestBuffer(*device, 256, BufferUsage::Uniform);
    const BufferHandle camSpotB = MakeTestBuffer(*device, 256, BufferUsage::Uniform);
    const BufferHandle cams[] = {camPrepass, camCascade0, camCascade1, camSpotA, camSpotB};
    for (const BufferHandle& cam : cams)
        ASSERT_TRUE(cam.IsValid());

    auto& binder = rs.Materials().Binder();
    const auto prepass = BuildDepthPassCamSet(binder, mat, DepthPassType::Prepass, 0, camPrepass);
    const auto cascade0 = BuildDepthPassCamSet(binder, mat, DepthPassType::ShadowCascade, 0, camCascade0);
    const auto cascade1 = BuildDepthPassCamSet(binder, mat, DepthPassType::ShadowCascade, 1, camCascade1);
    const auto spotA = BuildDepthPassCamSet(binder, mat, DepthPassType::SpotShadow, 0, camSpotA);
    const auto spotB = BuildDepthPassCamSet(binder, mat, DepthPassType::SpotShadow, 1, camSpotB);
    for (const DescriptorSetHandle& set : {prepass, cascade0, cascade1, spotA, spotB})
        ASSERT_TRUE(set.IsValid());
    EXPECT_NE(cascade0, cascade1) << "shadow cascade 1 binds cascade 0's camera";
    EXPECT_NE(prepass, cascade0) << "shadow cascade 0 binds the depth prepass's camera";
    EXPECT_NE(spotA, spotB) << "the second spot shadow pass binds the first one's camera";

    // The same pass in a fresh context hits the cache.
    EXPECT_EQ(prepass, BuildDepthPassCamSet(binder, mat, DepthPassType::Prepass, 0, camPrepass));

    for (const BufferHandle& cam : cams)
        device->DestroyBuffer(cam);
    rs.Shutdown();
    device->Shutdown();
}

// -- Test ---------------------------------------------------------------------
// DepthPassInstanceIndex gives each depth pass type and slice its own key: two slices of one type differ (two
// spot shadow passes of a view), and two types at one slice differ (the prepass and shadow cascade 0).
TEST(MaterialBinderTests, DepthPassInstanceIndex_EachTypeAndSliceHasItsOwnKey)
{
    const uint32_t typeCount = static_cast<uint32_t>(DepthPassType::Count);
    for (uint32_t type = 0; type < typeCount; ++type)
    {
        const auto passType = static_cast<DepthPassType>(type);
        const uint32_t sliceZero = DepthPassInstanceIndex(DepthPassParams(passType, 0));
        EXPECT_NE(sliceZero, DepthPassInstanceIndex(DepthPassParams(passType, 1))) << "depth pass type " << type;
        for (uint32_t other = type + 1; other < typeCount; ++other)
            EXPECT_NE(sliceZero, DepthPassInstanceIndex(DepthPassParams(static_cast<DepthPassType>(other), 0)))
                << "depth pass types " << type << " and " << other << " at slice 0";
    }
}

// -- Test ---------------------------------------------------------------------
// A per-pass set binds the window's upload ring and two pool rings. Each rotates once per
// device frame at IDevice::GetFrameRingDepth(). The set's content then repeats at that period and the
// device's set cache serves the same set again, not a new set every frame.
TEST(MaterialBinderTests, PerPassSet_RepeatsAtTheFrameRingDepth)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    auto meta = std::make_shared<ShaderMeta>();
    DescriptorSetMeta s{};
    s.Set = 3;
    for (const char* name : {"Cam", "MaterialParams", "BonePaletteAtlas"})
    {
        DescriptorBindingMeta b{};
        b.Binding    = static_cast<uint32_t>(s.Bindings.size());
        b.Name       = name;
        b.Type       = ShaderMetaBindingType::kStorageBuffer;
        b.Count      = 1;
        b.StagesMask = (1u << 0);
        s.Bindings.push_back(b);
    }
    meta->Sets.push_back(s);
    Material mat = Material::TestFactory::Create(GUID::Generate(), "PassRing", 16u);
    Material::TestFactory::SetShaderMeta(mat, meta);

    auto& binder = rs.Materials().Binder();
    auto& pool = rs.GetPerFrameWritePool();
    auto window = std::make_unique<RenderGraph::RGWindowFrame>(RenderGraph::MakeWindowRGFrame(*device));
    const DrawBindings draw{};
    std::vector<DescriptorSetHandle> sets;
    constexpr uint32_t kFrames = 18;
    for (uint32_t frame = 0; frame < kFrames; ++frame)
    {
        ASSERT_TRUE(device->BeginFrame());
        pool.BeginFrame(device->GetFrameIndex());
        window->UploadRing->BeginFrame(frame);
        binder.OnBeginFrame();
        auto pass = MakeEmptyPassContext();
        const auto cam = window->UploadRing->Allocate(256);
        pass.PassResources.Buffers.PushBack({HashStringId("Cam"), cam.Buffer, cam.Offset, 256});
        pass.PassResources.Buffers.PushBack(
            {HashStringId("MaterialParams"), pool.GetBuffer(FrameWriteUsage::MaterialParams), 0, 0});
        pass.PassResources.Buffers.PushBack(
            {HashStringId("BonePaletteAtlas"), pool.GetBuffer(FrameWriteUsage::BonePalette), 0, 0});
        const DescriptorSetHandle set = binder.BuildSetForBinding(pass, mat, 3, draw);
        ASSERT_TRUE(set.IsValid()) << "frame " << frame;
        sets.push_back(set);
        device->Present();
    }
    // A transient set's handle recurs with the device's pacing, so the oracle is the ring period:
    // the same set one ring depth later, and another set in the next frame.
    const uint32_t depth = device->GetFrameRingDepth();
    for (uint32_t frame = depth; frame < kFrames; ++frame)
    {
        EXPECT_EQ(sets[frame], sets[frame - depth])
            << "frame " << frame << " binds the ring slots of frame " << frame - depth
            << " but got another set: the set is built again instead of served from the device's set cache";
        EXPECT_NE(sets[frame], sets[frame - 1]) << "frame " << frame << " binds other ring slots than the frame before";
    }

    window.reset();
    rs.Shutdown();
    device->Shutdown();
}

// A finalized set 3 of buffers of one type, one binding a name, numbered in order.
static std::shared_ptr<ShaderMeta> MakeBufferSetMeta(uint32_t type, std::initializer_list<const char*> names)
{
    auto meta = std::make_shared<ShaderMeta>();
    DescriptorSetMeta s{};
    s.Set = 3;
    for (const char* name : names)
    {
        DescriptorBindingMeta b{};
        b.Binding    = static_cast<uint32_t>(s.Bindings.size());
        b.Name       = name;
        b.Type       = type;
        b.Count      = 1;
        b.StagesMask = (1u << 0);
        s.Bindings.push_back(b);
    }
    FinalizeSetLayout(s);
    meta->Sets.push_back(s);
    return meta;
}

// -- Test ---------------------------------------------------------------------
// A pass binds the same material in every frame. When the device's set cache holds the set of each
// ring slot, the bind of a frame uses again what the earlier frames built and requests no memory.
TEST(MaterialBinderTests, PerPassSet_ASteadyBindRequestsNoMemory)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    const auto meta = MakeBufferSetMeta(ShaderMetaBindingType::kStorageBuffer, {"Cam", "MaterialParams"});
    Material mat = Material::TestFactory::Create(GUID::Generate(), "SteadyBind", 16u);
    Material::TestFactory::SetShaderMeta(mat, meta);

    auto& binder = rs.Materials().Binder();
    auto& pool = rs.GetPerFrameWritePool();
    auto window = std::make_unique<RenderGraph::RGWindowFrame>(RenderGraph::MakeWindowRGFrame(*device));
    const DrawBindings draw{};
    const uint32_t depth = device->GetFrameRingDepth();
    const uint32_t warmFrames = 2 * depth;
    std::vector<uint64_t> requests;
    for (uint32_t frame = 0; frame < warmFrames + depth; ++frame)
    {
        ASSERT_TRUE(device->BeginFrame());
        pool.BeginFrame(device->GetFrameIndex());
        window->UploadRing->BeginFrame(frame);
        binder.OnBeginFrame();
        auto pass = MakeEmptyPassContext();
        const auto cam = window->UploadRing->Allocate(256);
        pass.PassResources.Buffers.PushBack({HashStringId("Cam"), cam.Buffer, cam.Offset, 256});
        pass.PassResources.Buffers.PushBack(
            {HashStringId("MaterialParams"), pool.GetBuffer(FrameWriteUsage::MaterialParams), 0, 0});
        DescriptorSetHandle set{};
        uint64_t count = 0;
        {
            Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
            set = binder.BuildSetForBinding(pass, mat, 3, draw);
            count = scope.Count();
        }
        ASSERT_TRUE(set.IsValid()) << "frame " << frame;
        if (frame >= warmFrames)
            requests.push_back(count);
        device->Present();
    }
    std::string perFrame;
    uint64_t total = 0;
    for (const uint64_t r : requests)
    {
        perFrame += std::to_string(r) + " ";
        total += r;
    }
    EXPECT_EQ(total, 0u) << "requests of the bind in each steady frame: " << perFrame;

    window.reset();
    rs.Shutdown();
    device->Shutdown();
}

// -- Test ---------------------------------------------------------------------
// The binder keeps one layout between binds on a thread. A bind of a material right after the bind of
// another material with more bindings gets the set of its own layout, the one the device caches.
TEST(MaterialBinderTests, PerPassSet_ABindAfterAnotherMaterialGetsTheSetOfItsOwnLayout)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    const auto metaA = MakeBufferSetMeta(ShaderMetaBindingType::kStorageBuffer, {"Cam", "MaterialParams"});
    const auto metaB = MakeBufferSetMeta(ShaderMetaBindingType::kStorageBuffer, {"MaterialParams"});
    Material matA = Material::TestFactory::Create(GUID::Generate(), "TwoBuffers", 16u);
    Material::TestFactory::SetShaderMeta(matA, metaA);
    Material matB = Material::TestFactory::Create(GUID::Generate(), "OneBuffer", 16u);
    Material::TestFactory::SetShaderMeta(matB, metaB);

    auto& binder = rs.Materials().Binder();
    auto& pool = rs.GetPerFrameWritePool();
    auto window = std::make_unique<RenderGraph::RGWindowFrame>(RenderGraph::MakeWindowRGFrame(*device));
    ASSERT_TRUE(device->BeginFrame());
    pool.BeginFrame(device->GetFrameIndex());
    window->UploadRing->BeginFrame(0);
    binder.OnBeginFrame();
    auto pass = MakeEmptyPassContext();
    const auto cam = window->UploadRing->Allocate(256);
    const BufferHandle params = pool.GetBuffer(FrameWriteUsage::MaterialParams);
    pass.PassResources.Buffers.PushBack({HashStringId("Cam"), cam.Buffer, cam.Offset, 256});
    pass.PassResources.Buffers.PushBack({HashStringId("MaterialParams"), params, 0, 0});

    const DrawBindings draw{};
    const DescriptorSetHandle setA = binder.BuildSetForBinding(pass, matA, 3, draw);
    const DescriptorSetHandle setB = binder.BuildSetForBinding(pass, matB, 3, draw);

    const DescriptorWrite writesA[] = {
        {.Binding = 0, .Type = DescriptorType::StorageBuffer, .Buffer = cam.Buffer, .Offset = cam.Offset, .Range = 256},
        {.Binding = 1, .Type = DescriptorType::StorageBuffer, .Buffer = params, .Offset = 0, .Range = 0}};
    const DescriptorWrite writesB[] = {
        {.Binding = 0, .Type = DescriptorType::StorageBuffer, .Buffer = params, .Offset = 0, .Range = 0}};
    ASSERT_TRUE(setA.IsValid());
    ASSERT_TRUE(setB.IsValid());
    EXPECT_NE(setA, setB);
    DescriptorSetLayoutDesc layoutA{};
    DescriptorSetLayoutDesc layoutB{};
    MaterialBuilder::FillSetLayout(metaA->Sets[0], layoutA);
    MaterialBuilder::FillSetLayout(metaB->Sets[0], layoutB);
    EXPECT_EQ(device->GetOrCreateDescriptorSet(layoutA, writesA, "Expected"), setA);
    EXPECT_EQ(device->GetOrCreateDescriptorSet(layoutB, writesB, "Expected"), setB);
    device->Present();

    window.reset();
    rs.Shutdown();
    device->Shutdown();
}

// -- Test ---------------------------------------------------------------------
// The kept layout is filled again for each bind. Two layouts of the same binding count and different
// binding types, bound one after the other, each get the set of their own layout.
TEST(MaterialBinderTests, PerPassSet_ABindAfterALayoutOfOtherTypesGetsTheSetOfItsOwnLayout)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    const auto metaStorage = MakeBufferSetMeta(ShaderMetaBindingType::kStorageBuffer, {"Cam"});
    const auto metaUniform = MakeBufferSetMeta(ShaderMetaBindingType::kUniformBuffer, {"Cam"});
    Material matStorage = Material::TestFactory::Create(GUID::Generate(), "StorageCam", 16u);
    Material::TestFactory::SetShaderMeta(matStorage, metaStorage);
    Material matUniform = Material::TestFactory::Create(GUID::Generate(), "UniformCam", 16u);
    Material::TestFactory::SetShaderMeta(matUniform, metaUniform);

    auto& binder = rs.Materials().Binder();
    auto& pool = rs.GetPerFrameWritePool();
    auto window = std::make_unique<RenderGraph::RGWindowFrame>(RenderGraph::MakeWindowRGFrame(*device));
    ASSERT_TRUE(device->BeginFrame());
    pool.BeginFrame(device->GetFrameIndex());
    window->UploadRing->BeginFrame(0);
    binder.OnBeginFrame();
    auto pass = MakeEmptyPassContext();
    const auto cam = window->UploadRing->Allocate(256);
    pass.PassResources.Buffers.PushBack({HashStringId("Cam"), cam.Buffer, cam.Offset, 256});

    const DrawBindings draw{};
    const DescriptorSetHandle setStorage = binder.BuildSetForBinding(pass, matStorage, 3, draw);
    const DescriptorSetHandle setUniform = binder.BuildSetForBinding(pass, matUniform, 3, draw);

    const DescriptorWrite writesStorage[] = {
        {.Binding = 0, .Type = DescriptorType::StorageBuffer, .Buffer = cam.Buffer, .Offset = cam.Offset, .Range = 256}};
    const DescriptorWrite writesUniform[] = {
        {.Binding = 0, .Type = DescriptorType::UniformBuffer, .Buffer = cam.Buffer, .Offset = cam.Offset, .Range = 256}};
    ASSERT_TRUE(setStorage.IsValid());
    ASSERT_TRUE(setUniform.IsValid());
    EXPECT_NE(setStorage, setUniform);
    DescriptorSetLayoutDesc layoutStorage{};
    DescriptorSetLayoutDesc layoutUniform{};
    MaterialBuilder::FillSetLayout(metaStorage->Sets[0], layoutStorage);
    MaterialBuilder::FillSetLayout(metaUniform->Sets[0], layoutUniform);
    EXPECT_EQ(device->GetOrCreateDescriptorSet(layoutStorage, writesStorage, "Expected"), setStorage);
    EXPECT_EQ(device->GetOrCreateDescriptorSet(layoutUniform, writesUniform, "Expected"), setUniform);
    device->Present();

    window.reset();
    rs.Shutdown();
    device->Shutdown();
}

// -- Test ---------------------------------------------------------------------
// The per-pass L1 is thread_local, so its slots outlive every binder that fills
// them. A slot is only safe to trust if what stamps it cannot recur once its
// writer is gone — an address recurs as soon as the allocator hands it back, and
// a per-binder frame counter starts from the same value in every binder, so
// neither identifies the writer on its own.
//
// Both binders are placement-constructed in one buffer to make that address
// reuse exact instead of incidental. Each binds its own buffer under the same
// per-pass key: a real build then gets a set that names the new buffer, and a
// handle from the dead binder's slot names the destroyed one.

TEST(MaterialBinderTests, PerPassL1_DoesNotServeADeadBindersHandle)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    auto meta = std::make_shared<ShaderMeta>();
    DescriptorSetMeta s{};
    s.Set = 3;
    DescriptorBindingMeta b{};
    b.Binding    = 0;
    b.Name       = "Cam";
    b.Type       = ShaderMetaBindingType::kUniformBuffer;
    b.Count      = 1;
    b.StagesMask = (1u << 0);
    s.Bindings.push_back(b);
    meta->Sets.push_back(s);

    Material mat = Material::TestFactory::Create(GUID::Generate(), "L1OwnerRecycle", 16u);
    Material::TestFactory::SetShaderMeta(mat, meta);

    auto firstCam = MakeTestBuffer(*device, 256, BufferUsage::Uniform);
    auto secondCam = MakeTestBuffer(*device, 256, BufferUsage::Uniform);
    ASSERT_TRUE(firstCam.IsValid() && secondCam.IsValid());

    DrawBindings draw{};
    const auto makePass = [&](BufferHandle cam) {
        auto pass = MakeEmptyPassContext();
        pass.PassInstanceIndex = 0;
        pass.PassResources.Buffers.PushBack({HashStringId("Cam"), cam, 0, 0});
        return pass;
    };

    alignas(MaterialBinder) std::byte storage[sizeof(MaterialBinder)];

    auto* first = new (storage) MaterialBinder(rs, *device);
    auto passFirst = makePass(firstCam);
    const auto hFirst = first->BuildSetForBinding(passFirst, mat, 3, draw);
    ASSERT_TRUE(hFirst.IsValid());
    first->~MaterialBinder();
    device->DestroyBuffer(firstCam);

    auto* second = new (storage) MaterialBinder(rs, *device);
    auto passSecond = makePass(secondCam);
    const auto hSecond = second->BuildSetForBinding(passSecond, mat, 3, draw);
    ASSERT_TRUE(hSecond.IsValid());
    second->~MaterialBinder();

    EXPECT_NE(hFirst, hSecond)
        << "A per-pass L1 slot filled by a destroyed binder was served to a new "
           "binder occupying its address. That set names the first binder's buffer, "
           "which is destroyed; the new binder's pass names another buffer, so a "
           "genuine build cannot return it. Whatever validates an L1 slot must not "
           "be a value a later binder can repeat.";

    device->DestroyBuffer(secondCam);
    rs.Shutdown();
    device->Shutdown();
}

// -- Test ---------------------------------------------------------------------
// Device-lost hole closure (twice-fatal: grass 'Grass' UBO + C3 EditorPreview).
// A statically-used set-2 uniform/storage buffer that resolves from neither
// DrawBindings nor PassResources must set the outUnresolvable flag, so
// BindMaterialForDraw SKIPS the draw instead of issuing it with an unbound
// descriptor — which under descriptor buffers is a garbage device address ->
// fetch fault -> device lost. When a provider exists, the flag stays false.
TEST(MaterialBinderTests, BuildSetForBindingFromMeta_FlagsUnresolvableStaticBuffer)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    // Set 2 declaring one SSBO with a name no source provides by default.
    DescriptorSetMeta setMeta{};
    setMeta.Set = 2;
    DescriptorBindingMeta b{};
    b.Binding    = 0;
    b.Name       = "NeedsProvider";
    b.Type       = ShaderMetaBindingType::kStorageBuffer;
    b.Count      = 1;
    b.StagesMask = 1u;
    setMeta.Bindings.push_back(b);

    Material mat = Material::TestFactory::Create(GUID::Generate(), "Unresolvable", 16u);
    Material::TestFactory::SetShaderMeta(mat, std::make_shared<ShaderMeta>());

    auto& binder = rs.Materials().Binder();

    // No provider anywhere -> flagged unresolvable (draw would be skipped).
    {
        auto pass = MakeEmptyPassContext();
        DrawBindings draw{};
        bool unresolvable = false;
        binder.BuildSetForBindingFromMeta(pass, mat, setMeta, draw, &unresolvable);
        EXPECT_TRUE(unresolvable)
            << "an unprovided statically-used SSBO must flag unresolvable so the draw is skipped "
               "instead of binding a garbage-address descriptor";
    }

    // Provider present in DrawBindings -> resolves, flag stays false.
    {
        auto buf = MakeTestBuffer(*device, 256, BufferUsage::Storage);
        ASSERT_TRUE(buf.IsValid());
        DrawBindings::BufferEntry bufs[] = {{HashStringId("NeedsProvider"), buf, 0, 256}};
        auto pass = MakeEmptyPassContext();
        DrawBindings draw{};
        draw.Buffers = bufs;
        bool unresolvable = false;
        auto h = binder.BuildSetForBindingFromMeta(pass, mat, setMeta, draw, &unresolvable);
        EXPECT_FALSE(unresolvable) << "a provided SSBO must not flag unresolvable";
        EXPECT_TRUE(h.IsValid());
        device->DestroyBuffer(buf);
    }

    rs.Shutdown();
    device->Shutdown();
}

// A draw skipped for an unbound buffer logs its binding once, also at binding 64 and above,
// past the width of the warn-once mask.
TEST(MaterialBinderTests, BuildSetForBindingFromMeta_LogsASkipAtAHighBindingOnce)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    // 64 is the first binding past the mask; 70 and 71 are two high bindings of one set.
    constexpr uint32_t kHighBindings[] = {64u, 70u, 71u};
    DescriptorSetMeta setMeta{};
    setMeta.Set = 0;
    for (const uint32_t binding : kHighBindings)
    {
        DescriptorBindingMeta b{};
        b.Binding    = binding;
        b.Name       = "HighBindingNeedsProvider" + std::to_string(binding);
        b.Type       = ShaderMetaBindingType::kStorageBuffer;
        b.Count      = 1;
        b.StagesMask = 1u;
        setMeta.Bindings.push_back(b);
    }

    Material mat = Material::TestFactory::Create(GUID::Generate(), "HighBinding", 16u);
    Material::TestFactory::SetShaderMeta(mat, std::make_shared<ShaderMeta>());
    auto& binder = rs.Materials().Binder();

    std::vector<std::string> errors;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&errors, Logger::LogLevel::Error);
        for (int draw = 0; draw < 2; ++draw)
        {
            auto pass = MakeEmptyPassContext();
            DrawBindings bindings{};
            bool unresolvable = false;
            binder.BuildSetForBindingFromMeta(pass, mat, setMeta, bindings, &unresolvable);
            EXPECT_TRUE(unresolvable) << "an unprovided buffer skips the draw";
        }
        Logger::Log::Flush();
    }
    for (const uint32_t binding : kHighBindings)
    {
        const std::string marker = "binding=" + std::to_string(binding) + " ";
        const auto skips = std::count_if(errors.begin(), errors.end(), [&marker](const std::string& line)
                                         { return line.find(marker) != std::string::npos; });
        EXPECT_EQ(skips, 1) << "the skip at binding " << binding << " logs once, not never and not per draw";
    }

    rs.Shutdown();
    device->Shutdown();
}

// -- Slot defaults --------------------------------------------------------------
// A sampled-image slot nothing provides is bound to a default of the slot's own shape: WebGPU
// validates every entry of a bind group against its layout, and a 2D colour default in a depth
// 2D-array slot (the shadow arrays a depth-only head's set 0 declared) invalidated the bind group
// and the frame's command buffer with it (#3368). A depth slot takes a reverse-Z-far depth texture
// of its view dimension and the comparison sampler; a cube slot a cube; a 2D-array slot an array.

namespace
{
DescriptorBindingMeta ImageBinding(const char* name, bool depth, bool arrayed, bool cube, bool multisample = false)
{
    DescriptorBindingMeta b{};
    b.Binding    = 9;
    b.Name       = name;
    b.Type       = ShaderMetaBindingType::kCombinedImageSampler;
    b.StagesMask = ShaderMetaStage::kFragment;
    DescriptorBindingMeta::ImageInfo image{};
    image.Dim         = 2;
    image.Depth       = depth;
    image.Arrayed     = arrayed;
    image.Cube        = cube;
    image.Multisample = multisample;
    b.Image = image;
    return b;
}
} // namespace

TEST(MaterialBinderTests, SlotDefault_HasTheSlotsShape)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));
    auto& binder = rs.Materials().Binder();
    // The sampler the binder writes beside a colour default: the material's own.
    const SamplerHandle materialSampler = rs.Textures().GetSampler(SamplerPreset::LinearRepeat);
    ASSERT_TRUE(materialSampler.IsValid());
    ASSERT_NE(materialSampler, rs.GetCascadeShadowSampler());

    const auto depthArray = binder.ResolveSlotDefault(ImageBinding("ge_shadowMapArray", true, true, false), materialSampler);
    EXPECT_EQ(depthArray.Texture, rs.GetCascadeShadowFallbackTexture());
    EXPECT_EQ(device->GetTextureFormat(depthArray.Texture), TextureFormat::D32_FLOAT);
    EXPECT_GT(device->GetTextureArrayLayers(depthArray.Texture), 1u) << "a 2D-array view";
    EXPECT_EQ(depthArray.Sampler, rs.GetCascadeShadowSampler()) << "a depth slot pairs with the comparison sampler";

    const auto depth2D = binder.ResolveSlotDefault(ImageBinding("ge_areaShadowMap", true, false, false), materialSampler);
    EXPECT_EQ(depth2D.Texture, rs.GetAreaShadowFallbackTexture());
    EXPECT_EQ(device->GetTextureFormat(depth2D.Texture), TextureFormat::D32_FLOAT);
    EXPECT_EQ(device->GetTextureArrayLayers(depth2D.Texture), 1u) << "a 2D view";
    EXPECT_EQ(depth2D.Sampler, rs.GetCascadeShadowSampler());

    const auto cube = binder.ResolveSlotDefault(ImageBinding("ge_irradianceCubeTex", false, false, true), materialSampler);
    EXPECT_TRUE(cube.Texture.IsValid());
    EXPECT_EQ(cube.Texture, rs.Textures().GetDefaultBlackCubeTexture());
    EXPECT_EQ(device->GetTextureArrayLayers(cube.Texture), 6u) << "a cube's six faces";
    EXPECT_EQ(cube.Sampler, materialSampler) << "a colour slot takes the material's sampler";

    const auto colourArray = binder.ResolveSlotDefault(ImageBinding("ge_shadowMomentsArray", false, true, false), materialSampler);
    EXPECT_TRUE(colourArray.Texture.IsValid());
    EXPECT_EQ(colourArray.Texture, rs.Textures().GetDefaultWhiteArrayTexture());
    EXPECT_EQ(colourArray.Sampler, materialSampler);

    const auto colour2D = binder.ResolveSlotDefault(ImageBinding("ge_brdfLUTTex", false, false, false), materialSampler);
    EXPECT_EQ(colour2D.Texture, rs.Textures().ResolveDefaultTexture("ge_brdfLUTTex"));
    EXPECT_NE(colour2D.Texture, depthArray.Texture);
    EXPECT_EQ(colour2D.Sampler, materialSampler);

    EXPECT_FALSE(binder.ResolveSlotDefault(ImageBinding("ge_sceneDepthMS", false, false, false, true), materialSampler).Texture.IsValid())
        << "a multisampled slot has no default; binding a single-sample one would be the wrong shape";
    EXPECT_FALSE(binder.ResolveSlotDefault(ImageBinding("ge_depthCube", true, false, true), materialSampler).Texture.IsValid())
        << "a depth cube has no default";

    rs.Shutdown();
    device->Shutdown();
}

// A sampled-image slot whose shape has no default (here a 3D texture) cannot be written, and an
// unwritten entry is an invalid bind group on WebGPU and a garbage descriptor under descriptor
// buffers: the set flags unresolvable so the draw is skipped, the same rule as an unbound buffer.
TEST(MaterialBinderTests, BuildSetForBindingFromMeta_FlagsAnUnresolvedSlotWithNoDefaultShape)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));
    auto& binder = rs.Materials().Binder();
    Material mat = Material::TestFactory::Create(GUID::Generate(), "NoDefaultShape", 16u);
    Material::TestFactory::SetShaderMeta(mat, std::make_shared<ShaderMeta>());

    DescriptorSetMeta setMeta{};
    setMeta.Set = 2;
    DescriptorBindingMeta volume = ImageBinding("gVolumeNobodyProvides", false, false, false);
    volume.Image->Dim = 3;
    setMeta.Bindings.push_back(volume);
    {
        auto pass = MakeEmptyPassContext();
        DrawBindings draw{};
        bool unresolvable = false;
        binder.BuildSetForBindingFromMeta(pass, mat, setMeta, draw, &unresolvable);
        EXPECT_TRUE(unresolvable) << "a slot with no default of its shape must skip the draw, not issue it unwritten";
    }

    // A shape that has a default resolves to it and leaves the draw in.
    setMeta.Bindings = {ImageBinding("ge_shadowMapArray", true, true, false)};
    {
        auto pass = MakeEmptyPassContext();
        DrawBindings draw{};
        bool unresolvable = false;
        binder.BuildSetForBindingFromMeta(pass, mat, setMeta, draw, &unresolvable);
        EXPECT_FALSE(unresolvable) << "a depth-array slot binds its default";
    }

    rs.Shutdown();
    device->Shutdown();
}

// -- Unfilled frame slots -------------------------------------------------------
// A set-0 frame slot of kFrameSlotKeywords on a pass without the slot's keyword is left out on purpose: a
// quiet Debug line. With the keyword, or for any other slot, the provider failed: a Warning.

TEST(MaterialBinderTests, ClassifyUnresolvedFrameSlot_IsExpectedOnlyForATableSlotWithoutItsKeyword)
{
    const StringId irradiance = HashStringId("ge_irradianceCube");
    EXPECT_EQ(ClassifyUnresolvedFrameSlot(0, irradiance, MaterialKeyword::None), UnresolvedSlotCase::Expected);
    EXPECT_EQ(ClassifyUnresolvedFrameSlot(0, irradiance, MaterialKeyword::IBL), UnresolvedSlotCase::Failed);
    EXPECT_EQ(ClassifyUnresolvedFrameSlot(2, irradiance, MaterialKeyword::None), UnresolvedSlotCase::Failed);
    EXPECT_EQ(ClassifyUnresolvedFrameSlot(0, HashStringId("ge_notAFrameSlot"), MaterialKeyword::None),
              UnresolvedSlotCase::Failed);
}

TEST(MaterialBinderTests, BuildSetForBindingFromMeta_QuietFrameSlotDoesNotHideAFailedProvider)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));
    auto& binder = rs.Materials().Binder();
    Material mat = Material::TestFactory::Create(GUID::Generate(), "QuietFrameSlot", 16u);
    Material::TestFactory::SetShaderMeta(mat, std::make_shared<ShaderMeta>());

    // Binding 41 of set 0 is used by no other test of this suite, so no earlier report holds its bits.
    DescriptorSetMeta setMeta{};
    setMeta.Set = 0;
    DescriptorBindingMeta shadowSlot = ImageBinding("ge_shadowMapArray", true, true, false);
    shadowSlot.Binding = 41;
    setMeta.Bindings.push_back(shadowSlot);

    const auto countLines = [](const std::vector<Logger::LogMessage>& lines, Logger::LogLevel level)
    {
        return std::count_if(lines.begin(), lines.end(), [level](const Logger::LogMessage& line)
                             { return line.Level == level && line.Message.find("binding=41 ") != std::string::npos; });
    };
    const auto bindWith = [&](MaterialKeyword passKeywords)
    {
        auto pass = MakeEmptyPassContext();
        pass.PassKeywords = passKeywords;
        DrawBindings draw{};
        bool unresolvable = false;
        binder.BuildSetForBindingFromMeta(pass, mat, setMeta, draw, &unresolvable);
        EXPECT_FALSE(unresolvable) << "the slot binds its default";
        Logger::Log::Flush();
    };

    // One capture spans the three steps, so the zero of step 3 is read from a sink that step 2 showed live.
    std::vector<Logger::LogMessage> lines;
    GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Debug);

    bindWith(MaterialKeyword::None);
    EXPECT_EQ(countLines(lines, Logger::LogLevel::Debug), 1) << "a pass without Shadows leaves the slot out on purpose";
    EXPECT_EQ(countLines(lines, Logger::LogLevel::Warning), 0);
    const bool namesTheMaterial = std::any_of(lines.begin(), lines.end(), [](const Logger::LogMessage& line)
                                              { return line.Message.find("material 'QuietFrameSlot'") != std::string::npos; });
    EXPECT_TRUE(namesTheMaterial);

    bindWith(MaterialKeyword::Shadows);
    EXPECT_EQ(countLines(lines, Logger::LogLevel::Warning), 1)
        << "the quiet report of step 1 must not take the report of a failed shadow provider";

    bindWith(MaterialKeyword::Shadows | MaterialKeyword::GTAO);
    EXPECT_EQ(countLines(lines, Logger::LogLevel::Warning), 1) << "a failed provider warns once";

    rs.Shutdown();
    device->Shutdown();
}

// -- InvalidateStickyBindsForPipeline -----------------------------------------
// Vulkan pipeline-layout-compatibility rule: when a pipeline switch keeps the
// set-N layout but changes set-(N+1)'s, only set-(N+1) and above are disturbed.
// MaterialBinder mirrors that on its sticky-bind tracking so the next descriptor
// walk only rebinds what the GPU actually invalidated. These tests pin the rule
// so a future change that over-clears (regressing back to "fill({}) on every
// pipeline change") is caught instead of silently re-introducing redundant
// vkCmdBindDescriptorSets calls in the per-draw hot path.

namespace
{

// Synthesize a fully-populated PassBindingContext so we can observe which
// slots InvalidateStickyBindsForPipeline preserves vs clears. Sets / layouts
// at indices [0..3] get distinct non-zero values; [4..7] stay default.
PassBindingContext MakePopulatedPassContext()
{
    PassBindingContext pass{};
    for (uint32_t i = 0; i < 4; ++i)
    {
        // Distinct, non-zero set handles + layout ids so a missed clear is
        // observable as the original value surviving.
        pass.CurrentSets[i]       = DescriptorSetHandle{0x100ull + i};
        pass.CurrentSetLayouts[i] = DescriptorSetLayoutId{1u + i};
    }
    return pass;
}

} // namespace

TEST(MaterialBinderTests, InvalidateStickyBinds_FirstDiffPreservesLowerSetsClearsHigher)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    auto& binder = rs.Materials().Binder();
    auto pass = MakePopulatedPassContext();

    // New pipeline shares set-0's layout (id=1) but set-1's layout differs (id=99).
    // Vulkan keeps set-0 sticky and disturbs sets [1..). Set-2 / set-3 had
    // distinct layouts on the prior pipeline; they're all cleared regardless
    // because firstDiff is the lowest mismatching set.
    const DescriptorSetLayoutId newLayouts[] = {
        DescriptorSetLayoutId{1u},   // same as prior pipeline -> set-0 sticky
        DescriptorSetLayoutId{99u},  // differs -> firstDiff
    };
    binder.InvalidateStickyBindsForPipeline(pass, newLayouts);

    EXPECT_EQ(pass.CurrentSets[0], DescriptorSetHandle{0x100ull})
        << "Set-0 layout unchanged across pipeline change; sticky bind must survive";
    for (uint32_t i = 1; i < kMaxDescriptorSets; ++i)
    {
        EXPECT_FALSE(pass.CurrentSets[i].IsValid())
            << "Set " << i << " is at or above firstDiff -> sticky bind must be cleared";
    }

    // Layout tracking: untouched below firstDiff (still {1}); rewritten from
    // firstDiff upward (set-1 -> {99}; sets without an entry in the new layouts
    // span fall back to default-constructed).
    EXPECT_EQ(pass.CurrentSetLayouts[0], DescriptorSetLayoutId{1u});
    EXPECT_EQ(pass.CurrentSetLayouts[1], DescriptorSetLayoutId{99u});
    for (uint32_t i = 2; i < kMaxDescriptorSets; ++i)
    {
        EXPECT_FALSE(pass.CurrentSetLayouts[i].IsValid())
            << "Slots beyond the new pipeline's layout span must clear to default";
    }

    rs.Shutdown();
    device->Shutdown();
}

TEST(MaterialBinderTests, InvalidateStickyBinds_AllLayoutsMatchPreservesEverySet)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    auto& binder = rs.Materials().Binder();
    auto pass = MakePopulatedPassContext();

    // Same layout ids as the populated context for slots [0..3]; trailing
    // slots stay default, which matches the prior pipeline's defaults too.
    const DescriptorSetLayoutId newLayouts[] = {
        DescriptorSetLayoutId{1u},
        DescriptorSetLayoutId{2u},
        DescriptorSetLayoutId{3u},
        DescriptorSetLayoutId{4u},
    };
    binder.InvalidateStickyBindsForPipeline(pass, newLayouts);

    for (uint32_t i = 0; i < 4; ++i)
    {
        EXPECT_EQ(pass.CurrentSets[i], DescriptorSetHandle{0x100ull + i})
            << "Identical layout at every slot must preserve every sticky bind (set " << i << ")";
        EXPECT_EQ(pass.CurrentSetLayouts[i], DescriptorSetLayoutId{1u + i});
    }

    rs.Shutdown();
    device->Shutdown();
}

TEST(MaterialBinderTests, InvalidateStickyBinds_FirstSlotDiffersClearsAllSets)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    auto& binder = rs.Materials().Binder();
    auto pass = MakePopulatedPassContext();

    // Set-0 layout differs -> firstDiff is 0, every set is disturbed.
    const DescriptorSetLayoutId newLayouts[] = {
        DescriptorSetLayoutId{42u},
    };
    binder.InvalidateStickyBindsForPipeline(pass, newLayouts);

    for (uint32_t i = 0; i < kMaxDescriptorSets; ++i)
    {
        EXPECT_FALSE(pass.CurrentSets[i].IsValid())
            << "Set-0 layout differs -> Vulkan disturbs all sets, sticky bind " << i << " must clear";
    }
    EXPECT_EQ(pass.CurrentSetLayouts[0], DescriptorSetLayoutId{42u});
    for (uint32_t i = 1; i < kMaxDescriptorSets; ++i)
    {
        EXPECT_FALSE(pass.CurrentSetLayouts[i].IsValid());
    }

    rs.Shutdown();
    device->Shutdown();
}

TEST(MaterialBinderTests, InvalidateStickyBinds_EmptyLayoutsConservativelyClearsAll)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    auto& binder = rs.Materials().Binder();
    auto pass = MakePopulatedPassContext();

    // Callers that didn't precompute layout ids fall back to clearing every
    // slot — same behavior as before the PR #74 smart-clear optimisation.
    binder.InvalidateStickyBindsForPipeline(
        pass, std::span<const DescriptorSetLayoutId>{});

    for (uint32_t i = 0; i < kMaxDescriptorSets; ++i)
    {
        EXPECT_FALSE(pass.CurrentSets[i].IsValid())
            << "Empty layout span must clear every sticky bind (legacy fallback)";
        EXPECT_FALSE(pass.CurrentSetLayouts[i].IsValid())
            << "Empty layout span must also clear layout tracking";
    }

    rs.Shutdown();
    device->Shutdown();
}

// -- Variant-cache cross-thread eviction queue --------------------------------
// The four variant caches in RenderServices are written from the render thread
// only. Material unregister callbacks can fire from any thread (asset reloader,
// GC worker); they hand off via EnqueueVariantCacheEviction, and the render
// thread drains at BeginWorldDrawFrame. These tests pin the contract:
//   1. Enqueue is safe under concurrent writers.
//   2. The drain is monotonic — every enqueued pointer is consumed exactly
//      once per BeginWorldDrawFrame call, no losses, no duplicates remaining.
// Drain itself is single-threaded by design, so we don't race readers/writers
// in the test — that's the very contract the deferred queue is here to enforce.

TEST(MaterialBinderTests, VariantCacheEviction_ConcurrentEnqueueAccumulates)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    ASSERT_EQ(rs.Materials().Variants().PendingEvictionCount(), 0u);

    // Fan out across 4 worker threads, each enqueueing 64 sentinel pointers.
    // Pointers are never dereferenced (Drain only does address comparison
    // against the cache key.material), so we can fabricate them from
    // integers — the real unregister path uses the actual Material*.
    constexpr int kThreads = 4;
    constexpr int kPerThread = 64;
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};

    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t)
    {
        workers.emplace_back([&, t]() {
            ready.fetch_add(1, std::memory_order_acq_rel);
            while (!go.load(std::memory_order_acquire))
                std::this_thread::yield();
            for (int i = 0; i < kPerThread; ++i)
            {
                const uintptr_t bits = (static_cast<uintptr_t>(t) << 32) | static_cast<uintptr_t>(i + 1);
                rs.Materials().Variants().EnqueueEviction(reinterpret_cast<const Material*>(bits));
            }
        });
    }

    while (ready.load(std::memory_order_acquire) < kThreads)
        std::this_thread::yield();
    go.store(true, std::memory_order_release);

    for (auto& w : workers)
        w.join();

    // Total = kThreads * kPerThread; mutex serialisation guarantees no losses.
    EXPECT_EQ(rs.Materials().Variants().PendingEvictionCount(),
              static_cast<size_t>(kThreads * kPerThread))
        << "Concurrent enqueues must accumulate — mutex must protect push_back";

    rs.Shutdown();
    device->Shutdown();
}

TEST(MaterialBinderTests, VariantCacheEviction_BeginWorldDrawFrameDrainsQueue)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    // Enqueue from this thread (the test's main thread, which will also play
    // the role of render thread when we call BeginWorldDrawFrame). Variant
    // caches are empty, so Drain finds nothing to erase — what we're pinning
    // here is that the queue itself is drained back to zero each frame.
    for (uintptr_t i = 1; i <= 32; ++i)
        rs.Materials().Variants().EnqueueEviction(reinterpret_cast<const Material*>(i));

    ASSERT_EQ(rs.Materials().Variants().PendingEvictionCount(), 32u);

    rs.BeginWorldDrawFrame();

    EXPECT_EQ(rs.Materials().Variants().PendingEvictionCount(), 0u)
        << "BeginWorldDrawFrame must drain the entire pending eviction queue";

    // Calling again on an empty queue must remain a no-op (Drain early-exits
    // when there's nothing pending).
    rs.BeginWorldDrawFrame();
    EXPECT_EQ(rs.Materials().Variants().PendingEvictionCount(), 0u);

    rs.Shutdown();
    device->Shutdown();
}
