// Execute the production bloom shaders on HDR textures. These tests measure
// pixels, including moving highlights and radius-boundary kernels; they do not
// duplicate the shader's filtering math on the CPU.
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "Engine/Rendering/PostProcessSettings.h"
#include "Mathematics/HalfFloat.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/QueryPool.h"
#include "Rendering/Materials/MaterialBuilder.h"
#include "Rendering/Materials/Shader/ShaderReflection.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

using namespace GameEngine::Rendering;
using GameEngine::Engine::Renderer::PostProcessSettings;

namespace
{
using Pixel = std::array<float, 4>;
using Value = std::variant<float, int32_t>;
using Params = std::map<std::string, Value>;

void Require(bool condition, const std::string& why)
{
    if (!condition) throw std::runtime_error(why);
}

// How the ForwardPlus.rendergraph passes that run a shader use it.
struct ShippedUse
{
    bool Compute = false; // the passes dispatch it as a ComputeShader node
    // The inputs bound to black when they do not resolve or their gate is off: the optional and gated inputs.
    std::vector<std::string> InputsBoundBlack;
};

ShippedUse ReadShippedUse(const std::string& shader)
{
    std::ifstream file(std::filesystem::path(GE_RENDERER_REPO_ROOT) / "Engine/Assets/RenderPipelines/ForwardPlus.rendergraph");
    Require(file.is_open(), "missing ForwardPlus.rendergraph");
    const auto graph = nlohmann::json::parse(file);
    const std::string package = "Shaders/" + shader + ".shaderpkg";
    ShippedUse use;
    for (const auto& pass : graph.at("passes"))
    {
        if (pass.value("shaderPkg", std::string()) != package) continue;
        use.Compute = pass.value("type", std::string()) == "ComputeShader";
        for (const auto& name : pass.value("optionalInputs", nlohmann::json::array()))
            use.InputsBoundBlack.push_back(name.get<std::string>());
        const nlohmann::json gates = pass.value("inputGates", nlohmann::json::object());
        for (const auto& gate : gates.items())
            use.InputsBoundBlack.push_back(gate.key());
    }
    return use;
}

// A deterministic sequence in [0, 1) that is the same on every platform and standard library.
class UnitSequence
{
public:
    explicit UnitSequence(uint32_t seed) : m_State(seed) {}
    float Next()
    {
        m_State = m_State * 1664525u + 1013904223u;
        return float(m_State >> 8) / 16777216.0f;
    }

private:
    uint32_t m_State;
};

// A fixed HDR scene for the bright pass: dark noise, texels around the threshold and knee, isolated
// hot texels above the firefly clamp, small colored lights and a bright 3x3 block.
std::vector<Pixel> BrightPassScene(uint32_t w, uint32_t h, uint32_t seed)
{
    UnitSequence random(seed);
    std::vector<Pixel> pixels(w * h);
    for (Pixel& px : pixels)
    {
        px = {random.Next() * 0.6f, random.Next() * 0.6f, random.Next() * 0.6f, 1.0f};
        const float pick = random.Next();
        if (pick < 0.08f)
        {
            const float v = 0.8f + random.Next() * 0.6f;
            px = {v, v * random.Next(), v * random.Next(), 1.0f};
        }
        else if (pick < 0.11f)
        {
            const float v = 50.0f + random.Next() * 6000.0f;
            px = {v * random.Next(), v, v * random.Next(), 1.0f};
        }
    }
    for (uint32_t y = 4; y < 7; ++y)
        for (uint32_t x = 5; x < 8; ++x)
            pixels[y * w + x] = {40.0f, 30.0f, 10.0f, 1.0f};
    return pixels;
}

// Each channel of each texel in [offset, offset + scale).
std::vector<Pixel> UniformNoise(uint32_t w, uint32_t h, uint32_t seed, float scale, float offset)
{
    UnitSequence random(seed);
    std::vector<Pixel> pixels(w * h);
    for (Pixel& px : pixels)
        for (float& channel : px)
            channel = random.Next() * scale + offset;
    return pixels;
}

// A reverse-Z depth with about half the texels at the background depth 0, where the depth veil is full.
// The other texels are in (0, 1), where the fixture's view makes the veil zero.
std::vector<Pixel> DepthWithBackground(uint32_t w, uint32_t h, uint32_t seed)
{
    std::vector<Pixel> pixels = UniformNoise(w, h, seed, 1.0f, 0.0f);
    for (Pixel& px : pixels)
        px[0] = px[1] < 0.5f ? 0.0f : std::max(px[0], 1e-3f);
    return pixels;
}

struct Image
{
    TextureHandle Handle{};
    uint32_t Width = 0, Height = 0;
    TextureFormat Format = TextureFormat::R32G32B32A32_FLOAT;
};

class BloomRendering : public ::testing::Test
{
protected:
    void SetUp() override
    {
#ifdef _WIN32
        _putenv_s("GE_HEADLESS_TEST", "1");
#else
        setenv("GE_HEADLESS_TEST", "1", 1);
#endif
        Utils::SetShaderPathResolver(+[](const std::filesystem::path& rel)
        {
            return std::filesystem::path(RENDERING_SHADER_OUTPUT_DIR) / rel;
        });
        DeviceDesc dd{};
        dd.preferredAPI = GraphicsAPI::Vulkan;
        dd.enableDynamicRendering = true;
        m_Device = DeviceFactory::CreateDevice(dd);
        if (!m_Device || !m_Device->Initialize(dd))
            GTEST_SKIP() << "No usable Vulkan device";
        m_Sampler = m_Device->CreateSampler(SamplerDesc::MaterialLinearClamp("BloomTests"));
        ASSERT_TRUE(m_Sampler.IsValid());
        BufferDesc bd{};
        bd.size = 2048;
        bd.usage = static_cast<uint32_t>(BufferUsage::Uniform | BufferUsage::Storage);
        bd.memoryUsage = BufferMemoryUsage::Upload;
        m_View = m_Device->CreateBuffer(bd);
        m_Exposure = m_Device->CreateBuffer(bd);
        ASSERT_TRUE(m_View.IsValid() && m_Exposure.IsValid());
        // Only near/far is read by bloom. A far distance of 1000 with sky depth
        // zero gives a deterministic full veil, independent of projection.
        std::array<float, 512> view{};
        view.fill(1000.0f);
        m_Device->UpdateBuffer(m_View, 0, sizeof(view), view.data());
        SetExposure(1.0f);
        m_Depth = Upload(1, 1, {{0, 0, 0, 0}});
    }

    void TearDown() override
    {
        if (!m_Device) return;
        m_Device->WaitForIdle();
        for (auto image : m_Images) m_Device->DestroyTexture(image.Handle);
        for (auto& [name, pipeline] : m_Pipelines)
            if (!pipeline.Use.Compute) m_Device->DestroyPipeline(pipeline.Handle); // the device owns cached compute pipelines
        if (m_Sampler.IsValid()) m_Device->DestroySampler(m_Sampler);
        if (m_View.IsValid()) m_Device->DestroyBuffer(m_View);
        if (m_Exposure.IsValid()) m_Device->DestroyBuffer(m_Exposure);
        m_Device->Shutdown();
    }

    void SetExposure(float scale)
    {
        std::array<uint32_t, 4> bytes{0, 1, 0, 0};
        std::memcpy(bytes.data(), &scale, sizeof(scale));
        m_Device->UpdateBuffer(m_Exposure, 0, sizeof(bytes), bytes.data());
    }

    // An RGBA32F render target, or with `storage` an RGBA16F storage image: the format of BloomA,
    // which the compute passes write.
    Image Allocate(uint32_t w, uint32_t h, bool storage = false)
    {
        const TextureFormat format = storage ? TextureFormat::R16G16B16A16_FLOAT : TextureFormat::R32G32B32A32_FLOAT;
        TextureDesc td{};
        td.width = w; td.height = h; td.depth = 1;
        td.mipLevels = td.arrayLayers = td.sampleCount = 1;
        td.format = static_cast<uint32_t>(format);
        td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource |
                                         (storage ? TextureUsage::UnorderedAccess : TextureUsage::RenderTarget) |
                                         TextureUsage::TransferSrc | TextureUsage::TransferDst);
        td.debugName = "BloomTests.Image";
        Image image{m_Device->CreateTexture(td), w, h, format};
        Require(image.Handle.IsValid(), "HDR image allocation failed");
        m_Images.push_back(image);
        return image;
    }

    Image Upload(uint32_t w, uint32_t h, const std::vector<Pixel>& pixels)
    {
        Require(pixels.size() == w * h, "upload extent mismatch");
        auto image = Allocate(w, h);
        auto upload = m_Device->CreateUploadBuffer(pixels.size() * sizeof(Pixel), "BloomTests.Upload");
        Require(upload.IsValid(), "upload allocation failed");
        m_Device->UpdateBuffer(upload, 0, pixels.size() * sizeof(Pixel), pixels.data());
        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(image.Handle, ResourceState::Undefined, ResourceState::CopyDest));
        cl->CopyBufferToTextureSubresource(upload, image.Handle, 0, 0, w, h, 0, w * sizeof(Pixel));
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(image.Handle, ResourceState::CopyDest, ResourceState::ShaderResource));
        cl->End();
        m_Device->ExecuteCommandLists({cl.get()});
        m_Device->WaitForIdle();
        m_Device->DestroyBuffer(upload);
        return image;
    }

    Image Solid(uint32_t w, uint32_t h, Pixel color)
    {
        return Upload(w, h, std::vector<Pixel>(w * h, color));
    }

    struct Pipeline
    {
        PipelineHandle Handle{};
        DescriptorSetLayoutDesc Layout{};
        ShaderMeta Meta{};
        ShippedUse Use;
    };

    void LoadCompute(const std::string& shader, Pipeline& p)
    {
        auto cs = Utils::LoadShaderFile((shader + ".comp.spv").c_str());
        Require(!cs.empty(), "missing production shader: " + shader);
        StageReflectionResult rcs{};
        Require(ReflectSpirv(ShaderStageKind::Compute, reinterpret_cast<const uint32_t*>(cs.data()),
                             cs.size() / 4, ReflectionOptions{}, rcs, nullptr), "compute reflection failed: " + shader);
        p.Meta = MergeStages({rcs});
        ComputePipelineDesc desc{};
        desc.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(cs));
        std::string why;
        Require(MaterialBuilder::BuildComputePipelineDescFromMeta(*m_Device, p.Meta, desc,
            MaterialBuilder::MergeMode::Auto, MaterialBuilder::PushConstantPolicy{},
            [&p](uint32_t set, DescriptorSetLayoutDesc& layout) { if (set == 0) p.Layout = layout; }, &why), why);
        p.Handle = m_Device->GetOrCreateComputePipeline(m_Device->InternComputePipeline(std::move(desc)));
    }

    Pipeline& GetPipeline(const std::string& shader)
    {
        auto [it, added] = m_Pipelines.try_emplace(shader);
        if (!added) return it->second;
        auto& p = it->second;
        p.Use = ReadShippedUse(shader);
        if (p.Use.Compute)
        {
            LoadCompute(shader, p);
            Require(p.Handle.IsValid(), "pipeline creation failed: " + shader);
            return p;
        }
        auto vs = Utils::LoadShaderFile("fullscreen_noinput.vert.spv");
        auto fs = Utils::LoadShaderFile((shader + ".frag.spv").c_str());
        Require(!vs.empty() && !fs.empty(), "missing production shader: " + shader);
        StageReflectionResult rvs{}, rfs{};
        ReflectionOptions opts{};
        Require(ReflectSpirv(ShaderStageKind::Vertex, reinterpret_cast<const uint32_t*>(vs.data()),
                            vs.size() / 4, opts, rvs, nullptr), "vertex reflection failed");
        Require(ReflectSpirv(ShaderStageKind::Fragment, reinterpret_cast<const uint32_t*>(fs.data()),
                            fs.size() / 4, opts, rfs, nullptr), "fragment reflection failed: " + shader);
        p.Meta = MergeStages({rvs, rfs});
        PipelineDesc desc{};
        desc.type = PipelineType::Graphics;
        desc.vertexShader = vs;
        desc.pixelShader = fs;
        MaterialBuilder::FormatsHint formats{};
        formats.ColorFormats = {static_cast<uint32_t>(TextureFormat::R32G32B32A32_FLOAT)};
        std::string why;
        Require(MaterialBuilder::BuildPipelineDescFromMeta(p.Meta, desc, formats,
            MaterialBuilder::MergeMode::Auto, MaterialBuilder::PushConstantPolicy{}, &why), why);
        p.Layout = desc.descriptorSetLayouts[0];
        p.Handle = m_Device->CreatePipeline(desc);
        Require(p.Handle.IsValid(), "pipeline creation failed: " + shader);
        return p;
    }

    // A fullscreen triangle into `image`, which is in the render-target state.
    static void Draw(CommandList& cl, const Pipeline& p, DescriptorSetHandle ds, const std::vector<uint8_t>& push,
                     Image image)
    {
        RenderPassDesc rp{};
        rp.colorTargets[0] = image.Handle;
        rp.colorTargetCount = 1;
        rp.clearColor[0] = true;
        rp.colorStoreOp[0] = RenderPassDesc::StoreOp::Store;
        cl.BeginRenderPass(rp);
        cl.SetViewport(0.0f, 0.0f, static_cast<float>(image.Width), static_cast<float>(image.Height));
        cl.SetScissor(0, 0, image.Width, image.Height);
        cl.SetPipeline(p.Handle);
        cl.BindDescriptorSet(0, ds, p.Handle);
        cl.SetPushConstantsById(p.Meta.PushConstants[0].Id, push.data(), push.size(), 0);
        cl.Draw(3, 1);
        cl.EndRenderPass();
    }

    // One invocation per output texel, in the shader's reflected workgroups, as the shipped pass dispatches.
    static void Dispatch(CommandList& cl, const Pipeline& p, DescriptorSetHandle ds, const std::vector<uint8_t>& push,
                         uint32_t w, uint32_t h)
    {
        const auto stage = p.Meta.Stages.find("cs");
        Require(stage != p.Meta.Stages.end() && stage->second.ComputeLocalSize.has_value(),
                "compute shader without a workgroup size");
        const auto group = *stage->second.ComputeLocalSize;
        cl.SetPipeline(p.Handle);
        cl.BindDescriptorSet(0, ds, p.Handle);
        cl.SetPushConstantsById(p.Meta.PushConstants[0].Id, push.data(), push.size(), 0);
        cl.Dispatch((w + group.X - 1) / group.X, (h + group.Y - 1) / group.Y, 1);
    }

    Image Render(const std::string& shader, uint32_t w, uint32_t h,
                 const std::map<std::string, Image>& inputs, const Params& overrides = {})
    {
        auto& p = GetPipeline(shader);
        Require(p.Meta.Sets.size() == 1 && p.Meta.Sets[0].Set == 0, "unexpected bloom descriptor sets");
        Require(p.Meta.PushConstants.size() == 1, "missing bloom push constants");
        const bool compute = p.Use.Compute;
        auto image = Allocate(w, h, compute);
        DescriptorSetDesc sd{};
        sd.layout = p.Layout;
        sd.transient = false;
        auto ds = m_Device->CreateDescriptorSet(sd);
        Require(ds.IsValid(), "descriptor allocation failed");
        for (const auto& binding : p.Meta.Sets[0].Bindings)
        {
            if (binding.Type == ShaderMetaBindingType::kCombinedImageSampler)
            {
                auto it = inputs.find(binding.Name);
                const auto& black = p.Use.InputsBoundBlack;
                const bool boundBlack = std::ranges::find(black, binding.Name) != black.end();
                Require(it != inputs.end() || boundBlack, "missing input " + binding.Name);
                auto handle = it == inputs.end() ? m_Depth.Handle : it->second.Handle;
                m_Device->UpdateCombinedImageSamplerBinding(ds, binding.Binding, handle, m_Sampler);
            }
            else if (binding.Type == ShaderMetaBindingType::kStorageImage && compute)
                m_Device->UpdateStorageImageBinding(ds, binding.Binding, image.Handle);
            else if (binding.Type == ShaderMetaBindingType::kStorageBuffer)
                m_Device->UpdateStorageBufferBinding(ds, binding.Binding, m_Exposure, 0, 16);
            else if (binding.Type == ShaderMetaBindingType::kUniformBuffer)
                m_Device->UpdateBufferBinding(ds, binding.Binding, m_View, 0, 2048);
            else throw std::runtime_error("unexpected bloom descriptor");
        }
        const Params defaults{
            {"bloomOctaves", int32_t(3)},
            {"bloomAntiFlicker", int32_t(1)},
            {"exposure", 1.0f}, {"threshold", 1.0f}, {"knee", 0.1f},
            {"intensity", 1.0f},
            {"bloomTintR", 1.0f}, {"bloomTintG", 1.0f}, {"bloomTintB", 1.0f},
            {"bloomDepthVeilTintR", 1.0f}, {"bloomDepthVeilTintG", 1.0f}, {"bloomDepthVeilTintB", 1.0f},
            {"bloomDepthVeilStart", 25.0f}, {"bloomDepthVeilEnd", 500.0f},
            {"bloomSampleScale", 1.0f}, {"bloomScatter", 0.5f}, {"bloomOctaveBlend", 1.0f},
            {"bloomLensDirtScatter", 0.5f}
        };
        const auto& range = p.Meta.PushConstants[0];
        std::vector<uint8_t> bytes(range.Size, 0);
        size_t seen = 0;
        for (const auto& member : range.Block.Members)
        {
            const Value* value = nullptr;
            if (auto overrideIt = overrides.find(member.Name); overrideIt != overrides.end())
            {
                ++seen;
                value = &overrideIt->second;
            }
            else if (auto defaultIt = defaults.find(member.Name); defaultIt != defaults.end())
                value = &defaultIt->second;
            if (!value) continue;
            Require(member.Offset + 4 <= bytes.size(), "invalid reflected offset");
            std::visit([&](auto v) { std::memcpy(bytes.data() + member.Offset, &v, 4); }, *value);
        }
        Require(seen == overrides.size(), "an override was absent from " + shader + " reflection");
        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        const ResourceState written = compute ? ResourceState::UnorderedAccess : ResourceState::RenderTarget;
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(image.Handle, ResourceState::Undefined, written));
        auto* queries = m_TimingEnabled ? m_Device->GetQueryPool() : nullptr;
        uint32_t start = ~0u, finish = ~0u;
        if (m_TimingEnabled)
        {
            Require(queries && queries->IsValid(), "GPU timestamps unavailable");
            queries->BeginFrame(0);
            queries->InvalidateCachedTimestampResults(0);
            queries->ResetQueries(cl.get());
            start = queries->WriteTimestamp(cl.get(), TimestampPoint::SpanBegin);
        }
        if (compute)
            Dispatch(*cl, p, ds, bytes, w, h);
        else
            Draw(*cl, p, ds, bytes, image);
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(image.Handle, written, ResourceState::ShaderResource));
        if (queries) finish = queries->WriteTimestamp(cl.get(), TimestampPoint::SpanEnd);
        cl->End();
        m_Device->ExecuteCommandLists({cl.get()});
        m_Device->WaitForIdle();
        if (queries)
        {
            uint64_t ticks = 0;
            Require(queries->GetTimestampSpanTicks(start, finish, ticks),
                    "GPU timing interval unavailable");
            m_TimedGpuMs += queries->TimestampToMs(ticks);
        }
        m_Device->DestroyDescriptorSet(ds);
        return image;
    }

    std::vector<Pixel> Read(Image image)
    {
        const bool half = image.Format == TextureFormat::R16G16B16A16_FLOAT;
        const size_t texelBytes = half ? 4 * sizeof(uint16_t) : sizeof(Pixel);
        const size_t size = image.Width * image.Height * texelBytes;
        auto rb = m_Device->CreateReadbackBuffer(size, "BloomTests.Readback");
        Require(rb.IsValid(), "readback allocation failed");
        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(image.Handle, ResourceState::ShaderResource, ResourceState::CopySource));
        cl->CopyTextureToBuffer(image.Handle, rb, image.Width, image.Height, 0, 0, 0, 0);
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(image.Handle, ResourceState::CopySource, ResourceState::ShaderResource));
        cl->End();
        m_Device->ExecuteCommandLists({cl.get()});
        m_Device->WaitForIdle();
        auto* data = m_Device->MapBuffer(rb);
        Require(data != nullptr, "readback map failed");
        std::vector<Pixel> pixels(image.Width * image.Height);
        if (half)
        {
            std::vector<uint16_t> halves(pixels.size() * 4);
            std::memcpy(halves.data(), data, size);
            for (size_t i = 0; i < halves.size(); ++i)
                pixels[i / 4][i % 4] = GameEngine::Mathematics::HalfToFloat(halves[i]);
        }
        else
            std::memcpy(pixels.data(), data, size);
        m_Device->UnmapBuffer(rb);
        m_Device->DestroyBuffer(rb);
        for (const auto& px : pixels)
            for (float channel : px) Require(std::isfinite(channel), "nonfinite bloom output");
        return pixels;
    }

    // The bright pass at half the extent of inputs' uHDR, as the shipped pipeline sizes BloomA.
    Image BrightPass(const std::map<std::string, Image>& inputs, const Params& overrides)
    {
        const Image& scene = inputs.at("uHDR");
        return Render("bloom_threshold", std::max(scene.Width / 2, 1u), std::max(scene.Height / 2, 1u), inputs,
                      overrides);
    }

    Image Prefilter(Image scene, int mode, const Params& overrides = {})
    {
        Params p = overrides;
        p["thresholdFree"] = int32_t(mode == 2);
        return BrightPass({{"uHDR", scene}, {"uDepth", m_Depth}}, p);
    }

    std::vector<Image> Pyramid(Image source, int count)
    {
        std::vector<Image> levels{source};
        for (int i = 1; i < count; ++i)
        {
            auto previous = levels.back();
            levels.push_back(Render("bloom_downsample", std::max(previous.Width / 2, 1u),
                std::max(previous.Height / 2, 1u), {{"uSrc", previous}},
                {}));
        }
        return levels;
    }

    Image Gather(const std::vector<Image>& levels, const PostProcessSettings& s)
    {
        std::map<std::string, Image> inputs;
        for (int i = 0; i < 8; ++i)
            inputs["uBloom" + std::to_string(i)] = levels[std::min(i, int(levels.size()) - 1)];
        return Render("bloom_octave_gather", levels[0].Width, levels[0].Height, inputs,
            {{"bloomOctaves", s.BloomOctaves}, {"bloomSampleScale", s.BloomSampleScale},
             {"bloomScatter", s.BloomScatter}, {"bloomOctaveBlend", s.BloomOctaveBlend}});
    }

    static double Energy(const std::vector<Pixel>& pixels, int channel = 0)
    {
        double sum = 0;
        for (const auto& px : pixels) sum += px[channel];
        return sum;
    }

    void ReleaseImagesAfter(size_t count)
    {
        m_Device->WaitForIdle();
        for (size_t i = count; i < m_Images.size(); ++i) m_Device->DestroyTexture(m_Images[i].Handle);
        m_Images.resize(count);
    }

    bool m_TimingEnabled = false;
    double m_TimedGpuMs = 0.0;
    std::unique_ptr<IDevice> m_Device;
    SamplerHandle m_Sampler{};
    BufferHandle m_View{}, m_Exposure{};
    Image m_Depth{};
    std::vector<Image> m_Images;
    std::map<std::string, Pipeline> m_Pipelines;
};

TEST_F(BloomRendering, EightDistinctOctavesMatchIndependentWeightedOracle)
{
    std::vector<Image> levels;
    const std::array<float, 8> values{0.125f, 3.0f, 0.75f, 11.0f, 2.0f, 7.0f, 1.5f, 19.0f};
    for (float v : values) levels.push_back(Solid(4, 4, {v, v * 0.25f, v * 0.5f, 0}));
    for (int count : {3, 4, 8})
        for (float scatter : {0.0f, 0.5f, 1.0f})
            for (float fade : {0.2f, 1.0f})
            {
                PostProcessSettings s{};
                s.BloomOctaves = count; s.BloomScatter = scatter; s.BloomOctaveBlend = fade;
                double sum = 0, total = 0;
                for (int i = 0; i < count; ++i)
                {
                    double w = std::pow(double(i + 1), double(scatter) * 5.0 - 2.5);
                    if (count > 3 && i == count - 1) w *= fade;
                    sum += values[i] * w; total += w;
                }
                for (const auto& px : Read(Gather(levels, s)))
                    EXPECT_NEAR(px[0], sum / total, 2e-5) << count << " " << scatter << " " << fade;
            }
}

TEST_F(BloomRendering, AdditiveGainRemainsLinearWhileScatteringChanges)
{
    auto scene = Solid(8, 8, {4, 2, 1, 1});
    auto highlights = Solid(4, 4, {2, 1, 0.5f, 0});
    auto scattered = Solid(4, 4, {1, 0.5f, 0.25f, 0});
    for (float fraction : {0.0f, 0.3f, 1.0f})
        for (float gain : {0.0f, 0.5f, 4.0f})
            for (const auto& px : Read(Render("bloom_combine", 8, 8,
                    {{"uHDR", scene}, {"uBloom", highlights}, {"uScattering", scattered}},
                    {{"bloomScatteringAmount", fraction}, {"intensity", gain}})))
                EXPECT_NEAR(px[0], 4.0f * (1 - fraction) + fraction + 2.0f * gain, 1e-5);
}

TEST_F(BloomRendering, HalationDoesNotTintMidtonesAndWorksWithoutBloom)
{
    for (float exposure : {0.001f, 1.0f, 16.0f})
    {
        SetExposure(exposure);
        for (float displayed : {0.0f, 0.18f, 0.8f, 4.0f})
        {
            auto scene = Solid(32, 16, {displayed / exposure, displayed / exposure, displayed / exposure, 1});
            auto source = Render("halation_prefilter", 16, 8, {{"uHDR", scene}},
                                 {{"useAutoExposure", int32_t(1)}});
            auto horizontal = Render("halation_blur_h", 16, 8, {{"uHighlights", source}},
                                     {{"halationRadius", 8.0f}});
            for (float amount : {0.0f, 0.5f, 2.0f})
            {
                auto result = Read(Render("halation_composite", 32, 16,
                    {{"uHDR", scene}, {"uHighlights", horizontal}},
                    {{"halationRadius", 8.0f}, {"halationIntensity", amount},
                     {"halationTintR", 1.0f}, {"halationTintG", 0.0f}, {"halationTintB", 0.0f}}));
                for (const auto& px : result)
                {
                    EXPECT_NEAR(px[0] * exposure, displayed + std::max(displayed - 1.0f, 0.0f) * amount, 3e-5);
                    EXPECT_NEAR(px[1] * exposure, displayed, 3e-5);
                    EXPECT_NEAR(px[2] * exposure, displayed, 3e-5);
                }
            }
        }
    }
}

TEST_F(BloomRendering, PureScatteringDoesNotSampleElidedHighlightAlias)
{
    auto scene = Solid(8, 8, {4, 2, 1, 1});
    auto scattered = Solid(4, 4, {1, 0.5f, 0.25f, 1});
    for (int invalidVeil : {0, 1})
        for (float gain : {0.0f, 0.0001f})
            for (const auto& px : Read(Render("bloom_combine", 8, 8,
                {{"uHDR", scene}, {"uBloom", scene}, {"uScattering", scattered}},
                {{"bloomScatteringAmount", 0.5f}, {"intensity", gain},
                 {"bloomDepthVeilEnabled", int32_t(invalidVeil)}, {"bloomDepthVeilIntensity", 1.0f},
                 {"bloomDepthVeilStart", 25.0f}, {"bloomDepthVeilEnd", 25.0f}})))
                EXPECT_NEAR(px[0], 2.5f, 1e-6) << "elided alias alpha must not add a white veil";
}

TEST_F(BloomRendering, HalationRadiusSpreadsHighlightsWithoutChangingEnergy)
{
    constexpr int w = 128, h = 128;
    std::vector<Pixel> pixels(w * h, {0.18f, 0.18f, 0.18f, 1});
    for (int y = 60; y < 68; ++y)
        for (int x = 60; x < 68; ++x) pixels[y * w + x] = {8, 8, 8, 1};
    auto scene = Upload(w, h, pixels);
    auto source = Render("halation_prefilter", w / 2, h / 2, {{"uHDR", scene}});
    double lastVariance = 0;
    for (float radius : {3.0f, 16.0f, 32.0f})
    {
        auto horizontal = Render("halation_blur_h", w / 2, h / 2, {{"uHighlights", source}},
                                 {{"halationRadius", radius}});
        auto result = Read(Render("halation_composite", w, h, {{"uHDR", scene}, {"uHighlights", horizontal}},
            {{"halationRadius", radius}, {"halationIntensity", 1.0f}, {"halationTintR", 1.0f}}));
        double added = 0, secondMoment = 0;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
            {
                const double v = result[y * w + x][0] - pixels[y * w + x][0];
                EXPECT_GE(v, -1e-5);
                added += v;
                secondMoment += v * ((x - 63.5) * (x - 63.5) + (y - 63.5) * (y - 63.5));
            }
        EXPECT_NEAR(added, 64.0 * 7.0, 0.1);
        EXPECT_GT(secondMoment / added, lastVariance);
        lastVariance = secondMoment / added;
        EXPECT_NEAR(result.front()[0], 0.18f, 1e-6) << "no full-frame red haze";
    }
}

TEST_F(BloomRendering, AntiFlickerBoundsAnIsolatedHotTexelAcrossExposure)
{
    for (float exposure : {0.01f, 1.0f, 8.0f})
    {
        SetExposure(exposure);
        std::vector<Pixel> pixels(64 * 32, {0, 0, 0, 1});
        pixels[16 * 64 + 32] = {600.0f / exposure, 150.0f / exposure, 0, 1};
        auto scene = Upload(64, 32, pixels);
        auto source = Prefilter(scene, 1, {{"useAutoExposure", int32_t(1)}});
        const auto result = Read(Pyramid(source, 2).back());
        float peak = 0;
        for (const auto& px : result) peak = std::max(peak, px[0] * exposure);
        EXPECT_LT(peak, 1.0f);
        EXPECT_GT(peak, 0.0f);
    }
}

TEST_F(BloomRendering, ScatteringPreservesUniformSceneAcrossExposureAndAmount)
{
    for (float brightness : {0.02f, 0.18f, 2.0f, 2000.0f})
    {
        const Pixel color{brightness, brightness * 0.5f, brightness * 0.25f, 1};
        auto scene = Solid(64, 32, color);
        for (float exposure : {0.0001f, 1.0f, 16.0f})
        {
            SetExposure(exposure);
            auto source = Prefilter(scene, 2, {{"useAutoExposure", int32_t(1)}});
            auto levels = Pyramid(source, 4);
            PostProcessSettings s{};

            s.BloomOctaves = 4;
            auto bloom = Gather(levels, s);
            for (float amount : {0.0f, 0.05f, 0.5f, 1.0f})
            {
                auto result = Read(Render("bloom_combine", 64, 32, {{"uHDR", scene}, {"uBloom", bloom}, {"uScattering", bloom}},
                    {{"bloomScatteringAmount", amount}, {"intensity", 0.0f}}));
                // The first octave is RGBA16F, as ScatteringA is: half precision bounds the error.
                float worst = 0.0f;
                for (const auto& pixel : result)
                    for (int c = 0; c < 3; ++c)
                        worst = std::max(worst, std::abs(pixel[c] - color[c]) / std::max(1e-5f, color[c] * 1e-3f));
                EXPECT_LE(worst, 1.0f) << "brightness " << brightness << ", exposure " << exposure << ", amount " << amount;
            }
        }
    }
}

TEST_F(BloomRendering, AdditiveIntensityIsLinearAndDoesNotDimTheScene)
{
    auto scene = Solid(64, 32, {4, 2, 1, 1});
    auto source = Prefilter(scene, 1);
    PostProcessSettings s{};

    auto bloom = Gather(Pyramid(source, 3), s);
    std::vector<double> gains;
    for (float amount : {0.0f, 0.25f, 1.0f, 4.0f})
    {
        auto result = Read(Render("bloom_combine", 64, 32, {{"uHDR", scene}, {"uBloom", bloom}, {"uScattering", bloom}},
            {{"intensity", amount}}));
        const double gain = Energy(result) / result.size() - 4.0;
        gains.push_back(gain);
    }
    EXPECT_NEAR(gains[0], 0.0, 1e-6);
    ASSERT_GT(gains[2], 0.1);
    EXPECT_NEAR(gains[1], gains[2] * 0.25, 1e-5);
    EXPECT_NEAR(gains[3], gains[2] * 4.0, 1e-5);
}

TEST_F(BloomRendering, ReconstructionUsesLinearSampling)
{
    auto source = Upload(2, 1, {{0, 0, 0, 0}, {1, 1, 1, 0}});
    auto bloom = Solid(1, 1, {0, 0, 0, 0});
    auto result = Read(Render("bloom_combine", 64, 1, {{"uHDR", source}, {"uBloom", bloom}, {"uScattering", bloom}},
                              {{"intensity", 0.0f}}));
    for (int x = 0; x < 64; ++x)
        EXPECT_NEAR(result[x][0], std::clamp((x + 0.5f) / 32.0f - 0.5f, 0.0f, 1.0f), 1e-5)
            << "pixel " << x;
}

TEST_F(BloomRendering, RadiusKernelIsContinuousAtEveryOctaveBoundary)
{
    std::vector<Pixel> pixels(512 * 256, {0, 0, 0, 0});
    for (int y = 120; y < 136; ++y)
        for (int x = 248; x < 264; ++x) pixels[y * 512 + x] = {4, 2, 1, 0};
    auto levels = Pyramid(Upload(512, 256, pixels), 8);
    for (float scatter : {0.0f, 0.5f, 1.0f})
    {
        for (int boundary = 3; boundary <= 8; ++boundary)
        {
            // At height 1024 the requested extent is Radius + 2.
            PostProcessSettings left{}, right{};

            left.BloomOctaves = right.BloomOctaves = 8;
            left.BloomScatter = right.BloomScatter = scatter;
            left.BloomRadius = float(boundary - 2) - 0.0001f;
            right.BloomRadius = float(boundary - 2) + 0.0001f;
            left.ResolveBloomPyramid(1024);
            right.ResolveBloomPyramid(1024);
            auto a = Read(Gather(levels, left));
            auto b = Read(Gather(levels, right));
            double difference = 0;
            for (size_t i = 0; i < a.size(); ++i) difference += std::abs(a[i][0] - b[i][0]);
            ASSERT_GT(Energy(a), 1.0);
            EXPECT_LT(difference / Energy(a), 0.002) << "octave " << boundary << ", scatter " << scatter;
        }
    }
}

TEST_F(BloomRendering, MovingSmallColoredHighlightKeepsEnergyAndHue)
{
    std::vector<double> modern;
    for (int phase = 0; phase <= 16; ++phase)
    {
        const float f = phase / 16.0f;
        std::vector<Pixel> pixels(64 * 32, {0, 0, 0, 1});
        // A subpixel emitter moving across one source pixel with constant energy.
        pixels[16 * 64 + 31] = {16 * (1 - f), 4 * (1 - f), 0, 1};
        pixels[16 * 64 + 32] = {16 * f, 4 * f, 0, 1};
        auto scene = Upload(64, 32, pixels);
        auto modernSource = Prefilter(scene, 1, {{"threshold", 0.0f}, {"knee", 0.0f}});
        auto a = Read(Pyramid(modernSource, 2).back());
        modern.push_back(Energy(a));
        EXPECT_NEAR(Energy(a, 1) / Energy(a), 0.25, 1e-5);
        EXPECT_NEAR(Energy(a, 2), 0.0, 1e-7);
    }
    const auto [lo, hi] = std::minmax_element(modern.begin(), modern.end());
    EXPECT_GT(*lo, 0.99); // quarter-resolution: 16 source units / 16 pixels
    EXPECT_LT((*hi - *lo) / *hi, 0.01);
    RecordProperty("modern_energy_min", *lo);
    RecordProperty("modern_energy_max", *hi);
}

TEST_F(BloomRendering, AdditiveDepthVeilSurvivesAtZeroHighlightIntensity)
{
    auto scene = Solid(64, 32, {0, 0, 0, 1});
    auto source = Prefilter(scene, 1, {{"bloomDepthVeilEnabled", int32_t(1)},
                                     {"bloomDepthVeilIntensity", 2.0f}});
    PostProcessSettings s{};

    auto bloom = Gather(Pyramid(source, 3), s);
    auto result = Read(Render("bloom_combine", 64, 32, {{"uHDR", scene}, {"uBloom", bloom}, {"uScattering", bloom}},
        {{"intensity", 0.0f}, {"bloomDepthVeilEnabled", int32_t(1)}, {"bloomDepthVeilIntensity", 2.0f}, {"bloomDepthVeilTintR", 0.25f},
         {"bloomDepthVeilTintG", 0.5f}, {"bloomDepthVeilTintB", 1.0f}}));
    for (const auto& px : result)
    {
        EXPECT_NEAR(px[0], 0.5f, 1e-5);
        EXPECT_NEAR(px[1], 1.0f, 1e-5);
        EXPECT_NEAR(px[2], 2.0f, 1e-5);
    }
}

TEST_F(BloomRendering, ScatteringRedistributesLightWithoutChangingItsMean)
{
    constexpr uint32_t width = 512, height = 256;
    std::vector<Pixel> pixels(width * height, {0.04f, 0.04f, 0.04f, 1.0f});
    for (uint32_t y = 104; y < 152; ++y)
        for (uint32_t x = 232; x < 280; ++x)
            pixels[y * width + x] = {16.0f, 4.0f, 0.5f, 1.0f};
    for (uint32_t y = 112; y < 144; ++y)
        pixels[y * width + 176] = {0.0f, 4.0f, 16.0f, 1.0f};
    pixels[128 * width + 336] = {2.0f, 16.0f, 4.0f, 1.0f};
    auto scene = Upload(width, height, pixels);
    const auto exportPixels = [&](const char* name, const std::vector<Pixel>& image)
    {
        if (const char* directory = std::getenv("GE_BLOOM_EVIDENCE_DIR"))
        {
            std::filesystem::create_directories(directory);
            std::ofstream file(std::filesystem::path(directory) / (std::string(name) + ".rgba32f"),
                               std::ios::binary);
            file.write(reinterpret_cast<const char*>(&width), sizeof(width));
            file.write(reinterpret_cast<const char*>(&height), sizeof(height));
            file.write(reinterpret_cast<const char*>(image.data()), image.size() * sizeof(Pixel));
            Require(file.good(), "could not write bloom evidence");
        }
    };
    exportPixels("source", pixels);
    for (int mode : {1, 2})
    {
        PostProcessSettings settings{};

        settings.BloomOctaves = 8;
        settings.BloomRadius = 4.0f;
        settings.ResolveBloomPyramid(height);
        auto bloom = Gather(Pyramid(Prefilter(scene, mode), settings.BloomOctaves), settings);
            auto result = Read(Render("bloom_combine", width, height, {{"uHDR", scene}, {"uBloom", bloom}, {"uScattering", bloom}},
            {{"bloomScatteringAmount", mode == 2 ? 0.05f : 0.0f}, {"intensity", mode == 2 ? 0.0f : 1.0f}}));
        if (mode == 2)
        {
            for (int c = 0; c < 3; ++c)
                EXPECT_NEAR(Energy(result, c), Energy(pixels, c), Energy(pixels, c) * 0.002);
            EXPECT_LT(result[128 * width + 256][0], pixels[128 * width + 256][0]);
            EXPECT_GT(result[128 * width + 225][0], pixels[128 * width + 225][0])
                << "the source must actually spread outside the emitter";
        }
        exportPixels(mode == 1 ? "additive" : "scattering", result);
    }
}

// Export the same stress scene used for visual inspection, and measure the
// halo outside the sharp emitter where reconstruction artifacts are visible.
TEST_F(BloomRendering, HighIntensityHaloHasSmoothFalloff)
{
    constexpr uint32_t width = 1024, height = 512;
    std::vector<Pixel> pixels(width * height, {0.001f, 0.001f, 0.001f, 1.0f});
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x)
        {
            const float dx = float(x) - 512.0f, dy = float(y) - 256.0f;
            const float coverage = std::clamp(22.5f - std::sqrt(dx*dx + dy*dy), 0.0f, 1.0f);
            pixels[y * width + x] = {0.001f + 32.0f * coverage,
                0.001f + 10.0f * coverage, 0.001f + 2.0f * coverage, 1.0f};
        }
    auto scene = Upload(width, height, pixels);
    PostProcessSettings settings{};

    settings.BloomOctaves = 8;
    settings.BloomRadius = 5.0f;
    settings.BloomScatter = 0.8f;
    settings.ResolveBloomPyramid(height);
    auto bloom = Gather(Pyramid(Prefilter(scene, 1), settings.BloomOctaves), settings);
    auto result = Read(Render("bloom_combine", width, height, {{"uHDR", scene}, {"uBloom", bloom}, {"uScattering", bloom}},
        {{"intensity", 8.0f}}));
    const auto display = [](float value) { return std::pow(value / (1.0f + value), 1.0f / 2.2f); };
    float largestStep = 0.0f;
    for (int y = 32; y < 480; ++y)
        for (int x = 32; x < 992; ++x)
        {
            const int dx = x - 512, dy = y - 256;
            if (dx*dx + dy*dy < 60*60) continue;
            const float c = display(result[y * width + x][0]);
            largestStep = std::max(largestStep, std::abs(c - display(result[y * width + x + 1][0])));
            largestStep = std::max(largestStep, std::abs(c - display(result[(y + 1) * width + x][0])));
        }
    EXPECT_LT(largestStep, 0.02f) << "visible pixel step in the outer halo";
    float ringMinimum = 1.0f, ringMaximum = 0.0f;
    for (int angle = 0; angle < 360; ++angle)
    {
        const float radians = angle * (3.14159265359f / 180.0f);
        const int x = 512 + static_cast<int>(std::lround(160.0f * std::cos(radians)));
        const int y = 256 + static_cast<int>(std::lround(160.0f * std::sin(radians)));
        const float value = display(result[y * width + x][0]);
        ringMinimum = std::min(ringMinimum, value);
        ringMaximum = std::max(ringMaximum, value);
    }
    EXPECT_LT(ringMaximum - ringMinimum, 0.02f) << "angular outline around a round emitter";
    // Compare complete isophote contours, not just brightness along one
    // circle. A smooth rounded square can pass a single-ring brightness test.
    float worstContourVariation = 0.0f;
    for (float level : {0.25f, 0.5f, 0.75f})
    {
        std::vector<float> radii;
        for (int angle = 0; angle < 360; angle += 3)
        {
            const float radians = angle * (3.14159265359f / 180.0f);
            bool found = false;
            for (float radius = 24.0f; radius < 254.0f; radius += 0.25f)
            {
                const float x = 512.0f + radius * std::cos(radians);
                const float y = 256.0f + radius * std::sin(radians);
                const int ix = static_cast<int>(x), iy = static_cast<int>(y);
                const float fx = x - ix, fy = y - iy;
                const float value = display(result[iy * width + ix][0]) * (1-fx) * (1-fy)
                    + display(result[iy * width + ix + 1][0]) * fx * (1-fy)
                    + display(result[(iy + 1) * width + ix][0]) * (1-fx) * fy
                    + display(result[(iy + 1) * width + ix + 1][0]) * fx * fy;
                if (value < level) { radii.push_back(radius); found = true; break; }
            }
            ASSERT_TRUE(found) << "contour left the image at level " << level << ", angle " << angle;
        }
        const auto [minimum, maximum] = std::minmax_element(radii.begin(), radii.end());
        const float mean = std::accumulate(radii.begin(), radii.end(), 0.0f) / radii.size();
        const float variation = (*maximum - *minimum) / mean;
        EXPECT_LT(variation, 0.02f) << "rounded-square contour at display level " << level;
        worstContourVariation = std::max(worstContourVariation, variation);
    }
    RecordProperty("maximum_contour_radius_variation", worstContourVariation);
    RecordProperty("maximum_display_step", largestStep);
    RecordProperty("halo_ring_display_range", ringMaximum - ringMinimum);
    if (const char* directory = std::getenv("GE_BLOOM_EVIDENCE_DIR"))
    {
        std::filesystem::create_directories(directory);
        const auto write = [&](const char* name, const std::vector<Pixel>& image)
        {
            std::ofstream file(std::filesystem::path(directory) / name, std::ios::binary);
            file.write(reinterpret_cast<const char*>(&width), sizeof(width));
            file.write(reinterpret_cast<const char*>(&height), sizeof(height));
            file.write(reinterpret_cast<const char*>(image.data()), image.size() * sizeof(Pixel));
            Require(file.good(), "could not write high-intensity bloom evidence");
        };
        write("high-intensity-source.rgba32f", pixels);
        write("high-intensity-additive.rgba32f", result);
    }
}

TEST_F(BloomRendering, WidePrefilterDoesNotEraseIsolatedThresholdedLights)
{
    std::vector<Pixel> pixels(64 * 32, {0, 0, 0, 1});
    pixels[16 * 64 + 32] = {0, 16, 4, 1};
    auto result = Read(Prefilter(Upload(64, 32, pixels), 1));
    float peak = 0.0f;
    for (const auto& pixel : result) peak = std::max(peak, pixel[1]);
    EXPECT_LT(peak, 0.9f) << "probe must be diluted below the threshold after averaging";
    EXPECT_GT(Energy(result, 1), 2.9)
        << "a bright emitter must survive even when its filtered peak falls below threshold";
    EXPECT_NEAR(Energy(result, 2) / Energy(result, 1), 0.25, 1e-5);
}

// The bright pass matches Fixtures/BloomBrightPassRecorded.txt per texel within RGBA16F precision at
// even extents, and its depth veil per texel and energy per channel at an odd extent. The scenes hold
// threshold and knee texels, fireflies, isolated outliers, small colored lights, a sample delta and a veil.
TEST_F(BloomRendering, BrightPassGivesTheRecordedTexels)
{
    struct Case
    {
        const char* Name;
        uint32_t Width, Height;
        Params Overrides;
        float AutoExposure;
    };
    const Params veil{{"bloomDepthVeilEnabled", int32_t(1)}, {"bloomDepthVeilIntensity", 2.0f},
                      {"bloomDepthVeilStart", 0.0f}, {"bloomDepthVeilEnd", 15.0f}};
    const std::vector<Case> cases{
        {"threshold-even", 24, 12, veil, 1.0f},
        {"threshold-odd", 641, 9, veil, 1.0f},
        {"scattering-even", 24, 12, {{"thresholdFree", int32_t(1)}}, 1.0f},
        {"single-tap-even", 24, 12, {{"bloomAntiFlicker", int32_t(0)}}, 1.0f},
        {"exposed-knee-even", 24, 12,
         {{"threshold", 2.0f}, {"knee", 0.5f}, {"useAutoExposure", int32_t(1)}, {"bloomDepthVeilEnabled", int32_t(1)},
          {"bloomDepthVeilIntensity", 2.0f}, {"bloomDepthVeilStart", 0.0f}, {"bloomDepthVeilEnd", 15.0f}},
         8.0f},
    };

    std::ifstream recordedFile(std::filesystem::path(GE_RENDERER_REPO_ROOT) /
                               "Engine/Tests/Fixtures/BloomBrightPassRecorded.txt");
    ASSERT_TRUE(recordedFile.is_open()) << "missing Fixtures/BloomBrightPassRecorded.txt";
    std::map<std::string, Pixel> recorded;
    for (std::string line; std::getline(recordedFile, line);)
    {
        if (line.empty() || line[0] == '#')
            continue;
        std::istringstream fields(line);
        std::string name;
        uint32_t x = 0, y = 0;
        Pixel px{};
        fields >> name >> x >> y >> px[0] >> px[1] >> px[2] >> px[3];
        recorded[name + " " + std::to_string(x) + " " + std::to_string(y)] = px;
    }

    size_t compared = 0;
    for (const Case& c : cases)
    {
        SetExposure(c.AutoExposure);
        const auto scene = Upload(c.Width, c.Height, BrightPassScene(c.Width, c.Height, 7));
        const auto delta = Upload(c.Width, c.Height, UniformNoise(c.Width, c.Height, 11, 0.6f, -0.3f));
        // The depth has the output's extent: each output texel reads one depth texel, the same for the
        // test's linear sampler and the pipeline's point sampler.
        const uint32_t outputWidth = c.Width / 2, outputHeight = c.Height / 2;
        const auto depth = Upload(outputWidth, outputHeight, DepthWithBackground(outputWidth, outputHeight, 13));
        const auto output = BrightPass({{"uHDR", scene}, {"uSampleDelta", delta}, {"uDepth", depth}}, c.Overrides);
        const auto texels = Read(output);
        // At an odd extent a shared sample lies up to 2 / (output width) input texels from where the
        // fragment pass read it. Next to a hot texel that moves bright-pass energy between neighbours,
        // so the rgb of an odd extent is compared as a sum per channel.
        const bool even = c.Width % 2 == 0 && c.Height % 2 == 0;
        std::array<double, 3> sum{}, wantSum{};
        for (uint32_t y = 0; y < output.Height; ++y)
            for (uint32_t x = 0; x < output.Width; ++x)
            {
                const std::string key = std::string(c.Name) + " " + std::to_string(x) + " " + std::to_string(y);
                const auto it = recorded.find(key);
                ASSERT_NE(it, recorded.end()) << "no recorded texel " << key;
                const Pixel& texel = texels[y * output.Width + x];
                for (int channel = 0; channel < 4; ++channel)
                {
                    const float want = it->second[channel];
                    if (channel < 3)
                    {
                        sum[channel] += texel[channel];
                        wantSum[channel] += want;
                    }
                    if (even || channel == 3)
                        EXPECT_NEAR(texel[channel], want, std::abs(want) * 2e-3f + 1e-4f) << key << " channel " << channel;
                }
                ++compared;
            }
        for (int channel = 0; channel < 3; ++channel)
            EXPECT_NEAR(sum[channel], wantSum[channel], wantSum[channel] * (even ? 2e-3 : 5e-2))
                << c.Name << " channel " << channel;
    }
    EXPECT_EQ(compared, recorded.size()) << "every recorded texel is compared";
}

TEST_F(BloomRendering, RequiredInputLeftOutIsRefused)
{
    try
    {
        Render("bloom_threshold", 2, 2, {{"uHDR", Solid(4, 4, {1, 1, 1, 1})}});
        FAIL() << "the graph does not declare uDepth optional or gated";
    }
    catch (const std::runtime_error& error)
    {
        EXPECT_STREQ(error.what(), "missing input uDepth");
    }
}
} // namespace
