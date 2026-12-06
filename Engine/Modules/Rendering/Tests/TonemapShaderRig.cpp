#include "TonemapShaderRig.h"

#include "Rendering/Common/Utils.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Materials/MaterialBuilder.h"
#include "Rendering/Materials/Shader/ShaderReflection.h"
#include "Rendering/Utils/CubeLut/CubeLutFileParser.h"
#include "SharedHeadlessDevice.h"
#include "Source/Passes/TonemapAces2Tables.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <vector>

#include <gtest/gtest.h>

namespace GameEngine::Rendering::TonemapShaderRigTesting
{

namespace
{

// A 33^3 .cube mapping each channel x to x * x over [0, 1] (red fastest, as the format orders it).
// Trilinear interpolation between its knots is within 1/4096 of x * x.
constexpr uint32_t kSquareLutSize = 33;

std::string SquareCubeLutText()
{
    std::string text = "LUT_3D_SIZE " + std::to_string(kSquareLutSize) + "\n";
    const float step = 1.0f / static_cast<float>(kSquareLutSize - 1);
    char line[96];
    for (uint32_t b = 0; b < kSquareLutSize; ++b)
        for (uint32_t g = 0; g < kSquareLutSize; ++g)
            for (uint32_t r = 0; r < kSquareLutSize; ++r)
            {
                const float rv = r * step, gv = g * step, bv = b * step;
                std::snprintf(line, sizeof(line), "%.7f %.7f %.7f\n", rv * rv, gv * gv, bv * bv);
                text += line;
            }
    return text;
}

// Writes the tonemap push-constant block BY NAME from the reflected layout. Returns false if any field
// the rig drives is missing, so a rename fails the test rather than leaving a zero the shader reads as
// a different mode.
bool BuildPushConstants(const PushConstantRangeMeta& pcr, const TonemapParams& p, const CubeLutGpuBindingState& lut,
                        float lutIntensity, std::vector<uint8_t>& out, std::string& missing)
{
    out.assign(pcr.Size, 0);

    struct FloatField
    {
        const char* Name;
        float Value;
        bool Seen;
    };
    struct IntField
    {
        const char* Name;
        int32_t Value;
        bool Seen;
    };

    FloatField floats[] = {
        {"exposure", p.Exposure, false},
        {"paperWhiteNits", p.PaperWhiteNits, false},
        {"maxOutputNits", p.MaxOutputNits, false},
        {"lutIntensity", lutIntensity, false},
        {"lut3dInMin", lut.In3DMin, false},
        {"lut3dInMax", lut.In3DMax, false},
        {"lut1dInMin", lut.In1DMin, false},
        {"lut1dInMax", lut.In1DMax, false},
    };
    IntField ints[] = {
        {"look", static_cast<int32_t>(p.Look), false},
        {"ditherMode", p.DitherMode, false},
        {"outEncoding", p.OutEncoding, false},
        {"preserveAlpha", p.PreserveAlpha, false},
        {"useAutoExposure", p.UseAutoExposure, false},
        {"lutInputEncoding", lut.InputEncoding, false},
        {"lutSize3d", lut.Size3D, false},
        {"lutSize1d", lut.Size1D, false},
        {"lutFlags", lut.Flags, false},
    };

    for (const auto& m : pcr.Block.Members)
    {
        for (auto& f : floats)
            if (m.Name == f.Name)
            {
                if (m.Offset + sizeof(float) > out.size())
                    return false;
                std::memcpy(out.data() + m.Offset, &f.Value, sizeof(float));
                f.Seen = true;
            }
        for (auto& i : ints)
            if (m.Name == i.Name)
            {
                if (m.Offset + sizeof(int32_t) > out.size())
                    return false;
                std::memcpy(out.data() + m.Offset, &i.Value, sizeof(int32_t));
                i.Seen = true;
            }
    }

    missing.clear();
    for (const auto& f : floats)
        if (!f.Seen)
            missing += std::string(f.Name) + " ";
    for (const auto& i : ints)
        if (!i.Seen)
            missing += std::string(i.Name) + " ";
    return missing.empty();
}

int OrdinalOf(const ShaderMeta& meta, uint32_t setIndex)
{
    std::vector<uint32_t> ord;
    ord.reserve(meta.Sets.size());
    for (const auto& s : meta.Sets)
        ord.push_back(s.Set);
    std::sort(ord.begin(), ord.end());
    ord.erase(std::unique(ord.begin(), ord.end()), ord.end());
    for (size_t i = 0; i < ord.size(); ++i)
        if (ord[i] == setIndex)
            return static_cast<int>(i);
    return -1;
}

} // namespace

const char* ModeName(Mode mode)
{
    switch (mode)
    {
        case Mode::Neutral: return "Neutral";
        case Mode::Filmic: return "Filmic";
        case Mode::Photographic: return "Photographic";
        case Mode::NoLook: return "NoLook";
    }
    return "?";
}

float Rgb::Peak() const
{
    return std::max(R, std::max(G, B));
}

std::string Fmt(const Rgb& c)
{
    char buf[128];
    std::snprintf(buf, sizeof(buf), "(%.6f, %.6f, %.6f)", c.R, c.G, c.B);
    return buf;
}

bool TonemapRig::Init(std::string& why, bool& fatal)
{
    fatal = true;
#ifdef _WIN32
    _putenv_s("GE_HEADLESS_TEST", "1");
#else
    setenv("GE_HEADLESS_TEST", "1", 1);
#endif

#ifdef RENDERING_SHADER_OUTPUT_DIR
    Utils::SetShaderPathResolver(
        +[](const std::filesystem::path& rel) -> std::filesystem::path
        {
            const std::filesystem::path outDir(RENDERING_SHADER_OUTPUT_DIR);
            std::error_code ec;
            std::filesystem::path direct = outDir / rel;
            if (std::filesystem::exists(direct, ec))
                return direct;
            return outDir.parent_path() / rel;
        });
#endif

    m_Device = SharedHeadlessDevice();
    if (!m_Device)
    {
        why = "Vulkan device init failed";
        fatal = false; // no GPU on this machine
        return false;
    }

    std::vector<uint8_t> vs, fs;
    try
    {
        vs = Utils::LoadShaderFile("fullscreen_noinput.vert.spv");
        fs = Utils::LoadShaderFile("tonemap.frag.spv");
    }
    catch (const std::exception& e)
    {
        why = std::string("shader load threw: ") + e.what();
        return false;
    }
    if (vs.empty() || fs.empty())
    {
        why = "fullscreen_noinput.vert.spv / tonemap.frag.spv not found — shaders not compiled";
        return false;
    }

    StageReflectionResult rvs{}, rfs{};
    ReflectionOptions ro{};
    if (!ReflectSpirv(ShaderStageKind::Vertex, reinterpret_cast<const uint32_t*>(vs.data()), vs.size() / 4, ro, rvs,
                      nullptr) ||
        !ReflectSpirv(ShaderStageKind::Fragment, reinterpret_cast<const uint32_t*>(fs.data()), fs.size() / 4, ro, rfs,
                      nullptr))
    {
        why = "SPIR-V reflection failed";
        return false;
    }
    m_Meta = MergeStages({rvs, rfs});

    if (m_Meta.PushConstants.empty() || m_Meta.PushConstants[0].Block.Members.empty())
    {
        why = "tonemap.frag exposes no reflected push-constant block";
        return false;
    }
    m_Pcr = m_Meta.PushConstants[0];

    PipelineDesc pd{};
    pd.type = PipelineType::Graphics;
    pd.vertexShader = vs;
    pd.pixelShader = fs;
    pd.debugName = "TonemapShaderRig";
    MaterialBuilder::FormatsHint fh{};
    fh.ColorFormats = {static_cast<uint32_t>(TextureFormat::R32G32B32A32_FLOAT)};
    std::string err;
    if (!MaterialBuilder::BuildPipelineDescFromMeta(m_Meta, pd, fh, MaterialBuilder::MergeMode::Auto,
                                                    MaterialBuilder::PushConstantPolicy{}, &err))
    {
        why = "BuildPipelineDescFromMeta: " + err;
        return false;
    }
    m_Pipeline = m_Device->CreatePipeline(pd);
    if (m_Pipeline == INVALID_HANDLE)
    {
        why = "CreatePipeline failed (R32G32B32A32_FLOAT colour target unsupported?)";
        return false;
    }

    TextureDesc srcD{};
    srcD.width = srcD.height = srcD.depth = 1;
    srcD.mipLevels = srcD.arrayLayers = srcD.sampleCount = 1;
    srcD.format = static_cast<uint32_t>(TextureFormat::R32G32B32A32_FLOAT);
    srcD.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
    srcD.debugName = "TonemapShaderRig.Scene";
    m_Src = m_Device->CreateTexture(srcD);

    TextureDesc dstD{};
    dstD.width = dstD.height = dstD.depth = 1;
    dstD.mipLevels = dstD.arrayLayers = dstD.sampleCount = 1;
    dstD.format = static_cast<uint32_t>(TextureFormat::R32G32B32A32_FLOAT);
    dstD.usage = static_cast<uint32_t>(TextureUsage::RenderTarget | TextureUsage::TransferSrc);
    dstD.debugName = "TonemapShaderRig.Out";
    m_Dst = m_Device->CreateTexture(dstD);

    m_Upload = m_Device->CreateUploadBuffer(16, "TonemapShaderRig.Upload");
    m_Readback = m_Device->CreateReadbackBuffer(16, "TonemapShaderRig.Readback");
    if (!m_Src.IsValid() || !m_Dst.IsValid() || !m_Upload.IsValid() || !m_Readback.IsValid())
    {
        why = "resource creation failed";
        return false;
    }

    SamplerDesc sd{};
    m_Sampler = m_Device->CreateSampler(sd);
    if (!m_Sampler.IsValid())
    {
        why = "CreateSampler failed";
        return false;
    }

    SamplerDesc lsd{};
    lsd.minFilter = lsd.magFilter = 1;                          // linear: the LUT is interpolated between its knots
    lsd.addressModeU = lsd.addressModeV = lsd.addressModeW = 2; // clamp
    m_LutSampler = m_Device->CreateSampler(lsd);
    m_IdentityLut = CreateIdentityCubeLutTextures(m_Device);
    CubeLutParseResult half{};
    if (!ParseCubeLutFromText("LUT_3D_SIZE 2\n"
                              "0 0 0\n0.5 0 0\n0 0.5 0\n0.5 0.5 0\n"
                              "0 0 0.5\n0.5 0 0.5\n0 0.5 0.5\n0.5 0.5 0.5\n",
                              half) ||
        !half.Ok || !CreateCubeLutGpuTextures(m_Device, half, TextureFormat::R16G16B16A16_FLOAT, m_HalfLut, &why) ||
        !m_IdentityLut.Lut3D.IsValid() || !m_IdentityLut.Lut1DStrip.IsValid())
    {
        why = "LUT tables failed: " + why;
        return false;
    }
    CubeLutParseResult square{};
    if (!ParseCubeLutFromText(SquareCubeLutText(), square) || !square.Ok ||
        !CreateCubeLutGpuTextures(m_Device, square, TextureFormat::R32G32B32A32_FLOAT, m_SquareLut, &why))
    {
        why = "square LUT failed: " + why + " " + square.Error;
        return false;
    }

    return BindDescriptors(pd, why);
}

Rgb TonemapRig::Run(const Rgb& stored, const TonemapParams& params)
{
    const float texel[4] = {stored.R, stored.G, stored.B, 1.0f};
    m_Device->UpdateBuffer(m_Upload, 0, sizeof(texel), texel);
    WriteExposureState(params);

    float lutIntensity = 0.0f;
    const CubeLutGpuBindingState lut = LutBinding(params.Lut, lutIntensity);
    std::vector<uint8_t> pc;
    std::string missing;
    if (!BuildPushConstants(m_Pcr, params, lut, lutIntensity, pc, missing))
    {
        ADD_FAILURE() << "push-constant block missing reflected fields: " << missing;
        return {};
    }

    auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
    cl->Begin();
    cl->Barrier(ResourceBarrier::CreateTextureBarrier(m_Src, m_SrcState, ResourceState::CopyDest));
    cl->CopyBufferToTextureSubresource(m_Upload, m_Src, 0, 0, 1, 1, 0, sizeof(texel));
    cl->Barrier(ResourceBarrier::CreateTextureBarrier(m_Src, ResourceState::CopyDest, ResourceState::ShaderResource));
    m_SrcState = ResourceState::ShaderResource;

    cl->Barrier(ResourceBarrier::CreateTextureBarrier(m_Dst, m_DstState, ResourceState::RenderTarget));
    RenderPassDesc rp{};
    rp.colorTargets[0] = m_Dst;
    rp.colorTargetCount = 1;
    rp.clearColor[0] = true;
    rp.colorStoreOp[0] = RenderPassDesc::StoreOp::Store;
    cl->BeginRenderPass(rp);
    cl->SetViewport(0, 0, 1, 1);
    cl->SetScissor(0, 0, 1, 1);
    m_Device->UpdateCombinedImageSamplerBinding(m_DsTex, m_Lut3dBinding, lut.Lut3D, m_LutSampler);
    m_Device->UpdateCombinedImageSamplerBinding(m_DsTex, m_Lut1dBinding, lut.Lut1DStrip, m_LutSampler);
    cl->SetPipeline(m_Pipeline);
    cl->BindDescriptorSet(m_TexSet, m_DsTex, m_Pipeline);
    if (m_SamplerSet != m_TexSet && m_DsSampler.IsValid())
        cl->BindDescriptorSet(m_SamplerSet, m_DsSampler, m_Pipeline);
    cl->SetPushConstantsById(m_PcRangeId, pc.data(), pc.size(), 0);
    cl->Draw(3, 1);
    cl->EndRenderPass();
    cl->Barrier(ResourceBarrier::CreateTextureBarrier(m_Dst, ResourceState::RenderTarget, ResourceState::CopySource));
    m_DstState = ResourceState::CopySource;
    cl->CopyTextureToBuffer(m_Dst, m_Readback, 1, 1, 0, 0, 0, 0);
    cl->End();

    std::vector<CommandList*> lists{cl.get()};
    m_Device->ExecuteCommandLists(lists);
    m_Device->WaitForIdle();

    Rgb out{};
    if (const void* p = m_Device->MapBuffer(m_Readback))
    {
        float v[4] = {0, 0, 0, 0};
        std::memcpy(v, p, sizeof(v));
        out = Rgb{v[0], v[1], v[2]};
        m_Device->UnmapBuffer(m_Readback);
    }
    else
    {
        ADD_FAILURE() << "readback map failed";
    }
    return out;
}

void TonemapRig::Shutdown()
{
    if (!m_Device)
        return;
    m_Device->WaitForIdle();

    if (m_DsSampler.IsValid() && m_DsSampler != m_DsTex)
        m_Device->DestroyDescriptorSet(m_DsSampler);
    m_DsSampler = {};
    if (m_DsTex.IsValid())
        m_Device->DestroyDescriptorSet(m_DsTex);
    m_DsTex = {};
    if (m_Pipeline != INVALID_HANDLE)
    {
        m_Device->DestroyPipeline(m_Pipeline);
        m_Pipeline = INVALID_HANDLE;
    }
    DestroyLut(m_SquareLut);
    DestroyLut(m_HalfLut);
    DestroyLut(m_IdentityLut);
    DestroySampler(m_LutSampler);
    DestroySampler(m_Sampler);
    DestroyBuffer(m_Aces2Tables);
    DestroyBuffer(m_Exposure);
    DestroyBuffer(m_Readback);
    DestroyBuffer(m_Upload);
    DestroyTexture(m_Dst);
    DestroyTexture(m_Src);
    m_SrcState = ResourceState::Undefined;
    m_DstState = ResourceState::Undefined;
    m_Device = nullptr;
    RetireSharedDeviceReleases();
}

void TonemapRig::DestroyTexture(TextureHandle& handle)
{
    if (handle.IsValid())
    {
        m_Device->DestroyTexture(handle);
        handle = {};
    }
}

void TonemapRig::DestroyBuffer(BufferHandle& handle)
{
    if (handle.IsValid())
    {
        m_Device->DestroyBuffer(handle);
        handle = {};
    }
}

void TonemapRig::DestroySampler(SamplerHandle& handle)
{
    if (handle.IsValid())
    {
        m_Device->DestroySampler(handle);
        handle = {};
    }
}

void TonemapRig::DestroyLut(CubeLutGpuTextures& lut)
{
    DestroyTexture(lut.Lut3D);
    DestroyTexture(lut.Lut1DStrip);
}

// uExposure ({scale, valid, preExposure, previousPreExposure}), as the auto exposure's resolve writes it.
void TonemapRig::WriteExposureState(const TonemapParams& params)
{
    if (void* p = m_Device->MapBuffer(m_Exposure))
    {
        const uint32_t valid = 1u;
        std::memcpy(p, &params.ExposureScale, 4);
        std::memcpy(static_cast<uint8_t*>(p) + 4, &valid, 4);
        std::memcpy(static_cast<uint8_t*>(p) + 8, &params.PreExposure, 4);
        std::memcpy(static_cast<uint8_t*>(p) + 12, &params.PreExposure, 4);
        m_Device->UnmapBuffer(m_Exposure);
    }
}

bool TonemapRig::BindDescriptors(const PipelineDesc& pd, std::string& why)
{
    bool hasColor = false, hasLut3d = false, hasLut1d = false;
    uint32_t colorSet = 0, colorBinding = 0, lutSet = 0;
    struct StorageSlot
    {
        const char* Name;
        bool Found;
        uint32_t Set;
        uint32_t Binding;
    };
    StorageSlot exposure{"uExposure", false, 0, 0};
    StorageSlot tables{"Aces2Tables", false, 0, 0};
    std::string undriven; // sampled inputs the rig does not drive
    for (const auto& s : m_Meta.Sets)
        for (const auto& b : s.Bindings)
        {
            if (b.Type == ShaderMetaBindingType::kCombinedImageSampler)
            {
                if (b.Name == "uHDRColor")
                {
                    hasColor = true;
                    colorSet = s.Set;
                    colorBinding = b.Binding;
                }
                else if (b.Name == "uLut3d")
                {
                    hasLut3d = true;
                    lutSet = s.Set;
                    m_Lut3dBinding = b.Binding;
                }
                else if (b.Name == "uLut1d")
                {
                    hasLut1d = true;
                    m_Lut1dBinding = b.Binding;
                }
                else
                {
                    undriven += b.Name + " ";
                }
            }
            else if (b.Type == ShaderMetaBindingType::kStorageBuffer)
            {
                for (StorageSlot* slot : {&exposure, &tables})
                    if (b.Name == slot->Name)
                    {
                        slot->Found = true;
                        slot->Set = s.Set;
                        slot->Binding = b.Binding;
                    }
            }
        }

    if (!hasColor)
    {
        why = "tonemap.frag exposes no combined image sampler named uHDRColor";
        return false;
    }
    const int ord = OrdinalOf(m_Meta, colorSet);
    if (ord < 0 || static_cast<size_t>(ord) >= pd.descriptorSetLayouts.size())
    {
        why = "uHDRColor's set has no layout";
        return false;
    }
    DescriptorSetDesc d{};
    d.layout = pd.descriptorSetLayouts[static_cast<size_t>(ord)];
    d.transient = false;
    d.debugName = "TonemapShaderRig.Set0";
    m_DsTex = m_Device->CreateDescriptorSet(d);
    if (!m_DsTex.IsValid())
    {
        why = "descriptor set creation failed";
        return false;
    }
    m_TexSet = colorSet;
    m_SamplerSet = colorSet;
    m_Device->UpdateCombinedImageSamplerBinding(m_DsTex, colorBinding, m_Src, m_Sampler);

    // The Cube LUT tables: Run binds the identity or a test LUT per draw.
    if (!hasLut3d || !hasLut1d || lutSet != m_TexSet)
    {
        why = "tonemap.frag's uLut3d / uLut1d are missing or outside the scene color's set";
        return false;
    }
    if (!undriven.empty())
    {
        why = "tonemap.frag samples inputs the rig does not drive: " + undriven;
        return false;
    }

    for (const StorageSlot* slot : {&exposure, &tables})
        if (!slot->Found || slot->Set != m_TexSet)
        {
            why = std::string("tonemap.frag's storage buffer ") + slot->Name +
                  " is missing or outside the scene color's set";
            return false;
        }

    // The exposure state: Run writes it per draw.
    BufferDesc sbd{};
    sbd.size = 16;
    sbd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    sbd.memoryUsage = BufferMemoryUsage::Upload;
    sbd.flags = BufferCreateFlags::PersistentlyMapped;
    sbd.debugName = "TonemapShaderRig.Exposure";
    m_Exposure = m_Device->CreateBuffer(sbd);
    if (!m_Exposure.IsValid())
    {
        why = "exposure state buffer failed";
        return false;
    }
    m_Device->UpdateStorageBufferBinding(m_DsTex, exposure.Binding, m_Exposure, 0, 16);

    // The ACES 2 tier tables: the generated payload the engine's TonemapPass uploads in production; an
    // unbound or zeroed block renders Filmic black.
    BufferDesc tbd{};
    tbd.size = Passes::kAces2TablesBytes;
    tbd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    tbd.memoryUsage = BufferMemoryUsage::Upload;
    tbd.flags = BufferCreateFlags::PersistentlyMapped;
    tbd.debugName = "TonemapShaderRig.Aces2Tables";
    m_Aces2Tables = m_Device->CreateBuffer(tbd);
    if (!m_Aces2Tables.IsValid())
    {
        why = "Aces2Tables SSBO failed";
        return false;
    }
    if (void* p = m_Device->MapBuffer(m_Aces2Tables))
    {
        std::memcpy(p, Passes::kAces2Tables, Passes::kAces2TablesBytes);
        m_Device->UnmapBuffer(m_Aces2Tables);
    }
    m_Device->UpdateStorageBufferBinding(m_DsTex, tables.Binding, m_Aces2Tables, 0, Passes::kAces2TablesBytes);

    m_PcRangeId = 0;
    const uint32_t rangeCount = m_Device->GetPipelinePushConstantRangeCount(m_Pipeline);
    for (uint32_t rid = 0; rid < rangeCount; ++rid)
    {
        PushConstantRangeInfo info{};
        if (m_Device->GetPipelinePushConstantRangeInfo(m_Pipeline, rid, info) && info.size >= m_Pcr.Size)
        {
            m_PcRangeId = rid;
            break;
        }
    }
    return true;
}

CubeLutGpuBindingState TonemapRig::LutBinding(RigLut which, float& intensity) const
{
    intensity = which == RigLut::None ? 0.0f : 1.0f;
    if (which == RigLut::None || which == RigLut::IdentityFallback)
        return IdentityCubeLutBinding(m_IdentityLut);
    CubeLutGpuBindingState lut{};
    lut.Lut3D = which == RigLut::Half ? m_HalfLut.Lut3D : m_SquareLut.Lut3D;
    lut.Lut1DStrip = m_IdentityLut.Lut1DStrip;
    lut.Size3D = which == RigLut::Half ? 2 : static_cast<int32_t>(kSquareLutSize);
    lut.Flags = 1;
    return lut;
}

namespace
{

// The rig of one test executable, built at the first SetUpTestSuite and kept until the last.
struct SharedTonemapRig
{
    TonemapRig Rig;
    bool Ready = false;
    bool Fatal = true;
    std::string Why;
};

SharedTonemapRig& GetSharedTonemapRig()
{
    static SharedTonemapRig shared;
    return shared;
}

} // namespace

void TonemapRigTest::SetUpTestSuite()
{
    SharedTonemapRig& shared = GetSharedTonemapRig();
    shared.Ready = shared.Rig.Init(shared.Why, shared.Fatal);
}

void TonemapRigTest::TearDownTestSuite()
{
    SharedTonemapRig& shared = GetSharedTonemapRig();
    shared.Rig.Shutdown();
    shared.Ready = false;
}

void TonemapRigTest::SetUp()
{
    const SharedTonemapRig& shared = GetSharedTonemapRig();
    if (shared.Ready)
        return;
    if (shared.Fatal)
        FAIL() << "tonemap rig could not be built: " << shared.Why;
    GTEST_SKIP() << "no usable Vulkan device on this machine: " << shared.Why;
}

TonemapRig& TonemapRigTest::Rig()
{
    return GetSharedTonemapRig().Rig;
}

} // namespace GameEngine::Rendering::TonemapShaderRigTesting
