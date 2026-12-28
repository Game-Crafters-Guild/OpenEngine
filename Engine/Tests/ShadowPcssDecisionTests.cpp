#include <gtest/gtest.h>

#include "Engine/Rendering/ShadowMinMaxPyramid.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "StagedTestPaths.h"
#include "SharedHeadlessDevice.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{
// Mirrors PcssProbe in shadow_pcss_probe.comp (std430).
struct PcssProbeCase
{
    std::array<float, 4> A{};
    std::array<float, 4> B{};
    std::array<float, 4> C{};
};
constexpr int kFieldSize = 64;
struct PcssProbeData
{
    std::array<uint32_t, 4> Meta{};
    std::array<float, 4> FieldParams{};
    std::array<float, 4> QueryParams{};
    std::array<PcssProbeCase, 1024> Cases{};
    std::array<std::array<float, 4>, 1024> Results{};
    std::array<float, kFieldSize * kFieldSize> Depth{};
};

enum class PcssProbeOp : uint32_t
{
    IsBlocker = 0,
    KernelProvesLit = 1,
    BoundedSearchTexels = 2,
    PenumbraTexels = 3,
    EarlyOutAgainstFilter = 4,
    QuadSharedSearch = 5,
    QuadSearchLanesAmong = 6,
    QuadMinimumFilter = 8,
};

PcssProbeCase OpCase(PcssProbeOp op, std::array<float, 4> a, float b0 = 0.0f, float b1 = 0.0f)
{
    return {a, {b0, b1, 0.0f, static_cast<float>(op)}};
}

PcssProbeCase IsBlockerCase(float tapDepth, float refDepth, float offsetU, float offsetV, float gradientU,
                            float gradientV)
{
    return {{tapDepth, refDepth, offsetU, offsetV},
            {gradientU, gradientV, 0.0f, static_cast<float>(PcssProbeOp::IsBlocker)}};
}

class ShadowPcssDecisionTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = MakeHeadlessDevice();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        m_Device->Shutdown();
    }

    // Runs the probe over `cases` with the field and parameters of `setup`, and
    // returns all four result components per case.
    std::vector<std::array<float, 4>> EvaluateAll(const std::vector<PcssProbeCase>& cases,
                                                  const PcssProbeData& setup)
    {
        std::vector<std::array<float, 4>> out;
        const auto bytes = Utils::ReadFile(
            (TestPaths::StagedRoot() / "Shaders" / "shadow_pcss_probe.comp.spv").string());
        EXPECT_FALSE(bytes.empty());
        EXPECT_LE(cases.size(), setup.Cases.size());
        if (bytes.empty() || cases.size() > setup.Cases.size())
            return out;
        DescriptorSetLayoutDesc layout{};
        DescriptorBinding binding{};
        binding.binding = 0;
        binding.type = DescriptorType::StorageBuffer;
        binding.count = 1;
        binding.shaderStages = kShaderStageCompute;
        layout.bindings = {binding};
        ComputePipelineDesc pipelineDesc{};
        pipelineDesc.ComputeShader = std::make_shared<const std::vector<uint8_t>>(bytes);
        pipelineDesc.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(layout));
        const auto pipeline =
            m_Device->GetOrCreateComputePipeline(m_Device->InternComputePipeline(pipelineDesc));
        EXPECT_TRUE(pipeline.IsValid());

        auto data = std::make_unique<PcssProbeData>(setup);
        data->Meta[0] = static_cast<uint32_t>(cases.size());
        std::copy(cases.begin(), cases.end(), data->Cases.begin());
        for (auto& result : data->Results)
            result.fill(-17.0f);
        BufferDesc desc{};
        desc.size = sizeof(PcssProbeData);
        desc.usage = static_cast<uint32_t>(BufferUsage::Storage);
        desc.memoryUsage = BufferMemoryUsage::Upload;
        const auto buffer = m_Device->CreateBuffer(desc);
        EXPECT_TRUE(buffer.IsValid());
        m_Device->UpdateBuffer(buffer, 0, sizeof(PcssProbeData), data.get());
        DescriptorSetDesc setDesc{};
        setDesc.layout = layout;
        const auto set = m_Device->CreateDescriptorSet(setDesc);
        m_Device->UpdateStorageBufferBinding(set, 0, buffer, 0, sizeof(PcssProbeData));
        auto command = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        command->Begin();
        command->SetPipeline(pipeline);
        command->BindDescriptorSet(0, set, pipeline);
        command->Dispatch(static_cast<uint32_t>((cases.size() + 63) / 64), 1, 1);
        command->End();
        m_Device->ExecuteCommandLists({command.get()});
        m_Device->WaitForIdle();
        auto read = std::make_unique<PcssProbeData>();
        if (void* mapped = m_Device->MapBuffer(buffer))
        {
            std::memcpy(read.get(), mapped, sizeof(PcssProbeData));
            m_Device->UnmapBuffer(buffer);
        }
        m_Device->DestroyBuffer(buffer);
        for (size_t i = 0; i < cases.size(); ++i)
            out.push_back(read->Results[i]);
        return out;
    }

    // Runs the probe over `cases` that need no field and returns one result per case.
    std::vector<float> Evaluate(const std::vector<PcssProbeCase>& cases)
    {
        std::vector<float> out;
        for (const auto& result : EvaluateAll(cases, *std::make_unique<PcssProbeData>()))
            out.push_back(result[0]);
        return out;
    }

    std::unique_ptr<IDevice> m_Device;
};
} // namespace

// A receiver tilted toward the light: its plane rises 0.2 in raw depth per UV
// along +U. The blocker search's taps compare against that plane, as the PCF
// taps do, so the receiver's own surface up-slope is not its own blocker.
TEST_F(ShadowPcssDecisionTest, SlopedReceiverIsNotItsOwnBlocker)
{
    const auto results = Evaluate({
        // The receiver surface itself, 0.01 UV up-slope (plane depth 0.502).
        IsBlockerCase(0.502f, 0.5f, 0.01f, 0.0f, 0.2f, 0.0f),
        // A caster 0.008 nearer the light than the plane there.
        IsBlockerCase(0.51f, 0.5f, 0.01f, 0.0f, 0.2f, 0.0f),
        // The same surface depth with the receiver-plane bias off: a flat reference.
        IsBlockerCase(0.502f, 0.5f, 0.01f, 0.0f, 0.0f, 0.0f),
    });
    ASSERT_EQ(results.size(), 3u);
    EXPECT_EQ(results[0], 0.0f) << "receiver surface up-slope";
    EXPECT_EQ(results[1], 1.0f) << "caster above the receiver plane";
    EXPECT_EQ(results[2], 1.0f) << "flat reference when the bias is off";
}

// The pyramid's lit exit stands for "every PCF tap of every kernel up to the cap
// is lit". Taps compare against the receiver plane, so on a slope the lowest
// reference in the kernel sits below the centre's: the receiver's own depth at
// the centre is not proof, a depth below the plane's lowest point is.
TEST_F(ShadowPcssDecisionTest, KernelLitProofHoldsForEveryTapOnTheReceiverPlane)
{
    const auto results = Evaluate({
        OpCase(PcssProbeOp::KernelProvesLit, {0.49f, 0.5f, 0.01f, 0.0f}),
        OpCase(PcssProbeOp::KernelProvesLit, {0.5f, 0.5f, 0.01f, 0.0f}, 0.2f, 0.0f),
        OpCase(PcssProbeOp::KernelProvesLit, {0.497f, 0.5f, 0.01f, 0.0f}, 0.2f, 0.0f),
        OpCase(PcssProbeOp::KernelProvesLit, {0.51f, 0.5f, 0.01f, 0.0f}),
        // A diagonal slope (0.1 per UV on both axes): the tap on the kernel's
        // diagonal sits 0.01 / sqrt(2) UV out on both axes, so its reference is
        // 0.0014 below the centre's. A per-axis maximum (0.001) misses it.
        OpCase(PcssProbeOp::KernelProvesLit, {0.4988f, 0.5f, 0.01f, 0.0f}, 0.1f, 0.1f),
    });
    ASSERT_EQ(results.size(), 5u);
    EXPECT_EQ(results[0], 1.0f) << "flat receiver, nothing nearer the light";
    EXPECT_EQ(results[1], 0.0f) << "slope: the centre depth is above the kernel's lowest tap reference";
    EXPECT_EQ(results[2], 1.0f) << "slope: below the kernel's lowest tap reference";
    EXPECT_EQ(results[3], 0.0f) << "an occluder in the kernel";
    EXPECT_EQ(results[4], 0.0f) << "diagonal slope: above the kernel's lowest tap reference";
}

// The search only sizes the kernel, and the kernel is clamped to the cap, so the
// search radius never exceeds the cap (nor drops below the minimum disk).
TEST_F(ShadowPcssDecisionTest, BlockerSearchIsBoundedByTheKernelCap)
{
    const auto results = Evaluate({
        OpCase(PcssProbeOp::BoundedSearchTexels, {20.0f, 3.0f, 2.0f, 0.0f}),
        OpCase(PcssProbeOp::BoundedSearchTexels, {20.0f, 1.0f, 2.0f, 0.0f}),
        OpCase(PcssProbeOp::BoundedSearchTexels, {2.5f, 3.0f, 2.0f, 0.0f}),
    });
    ASSERT_EQ(results.size(), 3u);
    EXPECT_FLOAT_EQ(results[0], 3.0f) << "wide search bounded by the cap";
    EXPECT_FLOAT_EQ(results[1], 2.0f) << "never below the minimum disk";
    EXPECT_FLOAT_EQ(results[2], 2.5f) << "a search inside the cap is unchanged";
}

// A search that finds no blocker is not proof the receiver is lit: the kernel is
// the minimum one (one texel) and the filter decides. A found blocker gives the
// physical penumbra, clamped to the cap.
TEST_F(ShadowPcssDecisionTest, NoBlockerFoundGivesTheMinimumKernel)
{
    // 0.1 m texels, a 100 m depth span, tan(half angle) 0.01, a 0.5 m cap.
    const auto results = Evaluate({
        OpCase(PcssProbeOp::PenumbraTexels, {-1.0f, 0.5f, 100.0f, 0.01f}, 0.1f, 0.5f),
        OpCase(PcssProbeOp::PenumbraTexels, {0.7f, 0.5f, 100.0f, 0.01f}, 0.1f, 0.5f),
        OpCase(PcssProbeOp::PenumbraTexels, {0.9f, 0.5f, 100.0f, 0.1f}, 0.1f, 0.5f),
    });
    ASSERT_EQ(results.size(), 3u);
    EXPECT_FLOAT_EQ(results[0], 1.0f) << "no blocker: the minimum kernel";
    EXPECT_NEAR(results[1], 2.0f, 1e-4f) << "20 m behind at tan 0.01: 0.2 m, two texels";
    EXPECT_NEAR(results[2], 5.0f, 1e-4f) << "clamped to the 0.5 m cap";
}

// The pyramid early-out stands for the full path's own result: the probe runs
// the blocker search and the PCF over a depth field (taps as the comparison
// sampler reads them, border texels lit) and compares each verdict bit for bit.
// The fields put blockers at the edge of the query, receivers within a texel
// of the lit and shadowed tests on slopes, kernels at the cap, at the map edge and at one texel,
// the receiver-plane term at its bound, and receivers at a caster's exact depth.
TEST_F(ShadowPcssDecisionTest, PyramidEarlyOutGivesTheFullFiltersResult)
{
    // 0.05 m texels, a 100 m depth span, tan(half angle) 0.01, a 0.5 m cap: the
    // cap is 10 texels and the penumbra is 20 texels per unit of depth gap.
    auto setup = std::make_unique<PcssProbeData>();
    setup->Meta = {0u, 2u, 5u, 16u};
    setup->FieldParams = {100.0f, 0.01f, 0.05f, 0.5f};
    setup->QueryParams = {Engine::Renderer::ShadowMinMaxPyramid::kQueryMarginTexels, 0.0f, 0.0f, 0.0f};
    const float capTexels = 10.0f;

    std::mt19937 rng(341u);
    auto uniform = [&rng](float lo, float hi) { return std::uniform_real_distribution<float>(lo, hi)(rng); };
    auto integer = [&rng](int lo, int hi) { return std::uniform_int_distribution<int>(lo, hi)(rng); };
    const std::array<float, 8> heights = {0.31f, 0.33f, 0.36f, 0.4f, 0.45f, 0.52f, 0.65f, 0.9f};

    int verdicts = 0;
    int planeTermVerdicts = 0;
    int tieVerdicts = 0;
    int narrowCapVerdicts = 0;
    int mismatches = 0;
    for (int scenario = 0; scenario < 16; ++scenario)
    {
        // Field 8 is one caster over the whole map, with receivers deep under
        // it: the widest kernel is shadowed up to the map edge.
        const bool covered = scenario == 8;
        // Fields 9-12 test the receiver-plane term of the shadowed proof. Their light
        // is 10 times wider (200 texels of penumbra per unit of depth gap), so a
        // caster a little above the receiver gives the widest kernel.
        const bool planeTerm = scenario >= 9 && scenario <= 12;
        setup->FieldParams[1] = planeTerm ? 0.1f : 0.01f;
        // Fields 13-14 put receivers at a plateau's exact depth with no slope.
        const bool tie = scenario == 13 || scenario == 14;
        // Field 15 caps the penumbra under one texel, so every kernel is the one-texel minimum.
        const bool narrowCap = scenario == 15;
        setup->FieldParams[3] = narrowCap ? 0.02f : 0.5f;
        std::vector<PcssProbeCase> cases;
        if (planeTerm)
        {
            // One caster over the whole map, and receivers on a diagonal slope far
            // from the map edge.
            const float caster = 0.6f;
            const float slope = 0.5f;
            setup->Depth.fill(caster);
            const float gu = (scenario & 1) != 0 ? slope : -slope;
            const float gv = (scenario & 2) != 0 ? slope : -slope;
            while (cases.size() < setup->Cases.size())
            {
                // The caster lies `drop` times cap * |slope| / kFieldSize above the
                // receiver. Under 2 (the L1 plane term) some up-slope taps of the
                // widest kernel are lit; half the cases sit there, half just past 2.
                const float drop = cases.size() % 2 == 1 ? uniform(1.02f, 1.2f) : uniform(2.02f, 2.4f);
                const float refDepth = caster - drop * capTexels * slope / kFieldSize;
                const float u = (24.0f + uniform(0.0f, 16.0f)) / kFieldSize;
                const float v = (24.0f + uniform(0.0f, 16.0f)) / kFieldSize;
                cases.push_back({{u, v, refDepth, uniform(0.0f, 6.2831853f)},
                                 {gu, gv, capTexels, static_cast<float>(PcssProbeOp::EarlyOutAgainstFilter)}});
            }
        }
        else
            setup->Depth.fill(covered ? 0.9f : 0.3f);
        for (int r = 0; r < (covered || planeTerm ? 0 : 6); ++r)
        {
            const int x0 = integer(-8, 63);
            const int y0 = integer(-8, 63);
            const int w = integer(3, 28);
            const int h = integer(3, 28);
            const float height = heights[static_cast<size_t>(integer(0, 7))];
            for (int y = std::max(y0, 0); y < std::min(y0 + h, kFieldSize); ++y)
                for (int x = std::max(x0, 0); x < std::min(x0 + w, kFieldSize); ++x)
                    setup->Depth[static_cast<size_t>(y * kFieldSize + x)] = height;
        }

        while (cases.size() < setup->Cases.size())
        {
            float u = uniform(0.0f, 1.0f);
            const float v = uniform(0.0f, 1.0f);
            if (covered)
            {
                // The outer taps' 2x2 footprints reach the map edge.
                const float edge = uniform(capTexels, capTexels + 2.5f) / kFieldSize;
                u = integer(0, 1) == 1 ? edge : 1.0f - edge;
            }
            const int tx = std::min(static_cast<int>(u * kFieldSize), kFieldSize - 1);
            const int ty = std::min(static_cast<int>(v * kFieldSize), kFieldSize - 1);
            const float surface = setup->Depth[static_cast<size_t>(ty * kFieldSize + tx)];
            float refDepth = 0.0f;
            if (covered)
                refDepth = uniform(0.3f, 0.4f);
            else if (tie)
                refDepth = integer(0, 1) == 1 ? surface : heights[static_cast<size_t>(integer(0, 7))];
            else
                refDepth = surface + uniform(-0.02f, 0.05f);
            const bool sloped = !tie && integer(0, 1) == 1;
            const float gu = sloped ? uniform(-0.3f, 0.3f) : 0.0f;
            const float gv = sloped ? uniform(-0.3f, 0.3f) : 0.0f;
            const float searchTexels = integer(0, 1) == 1 ? capTexels : uniform(2.0f, capTexels);
            cases.push_back({{u, v, refDepth, uniform(0.0f, 6.2831853f)},
                             {gu, gv, searchTexels, static_cast<float>(PcssProbeOp::EarlyOutAgainstFilter)}});
        }

        const auto results = EvaluateAll(cases, *setup);
        ASSERT_EQ(results.size(), cases.size());
        for (size_t i = 0; i < results.size(); ++i)
        {
            const auto& r = results[i];
            if (r[1] < 0.0f)
                continue;
            ++verdicts;
            if (planeTerm)
                ++planeTermVerdicts;
            if (tie)
                ++tieVerdicts;
            if (narrowCap)
                ++narrowCapVerdicts;
            if (r[0] != r[1] && ++mismatches <= 5)
                ADD_FAILURE() << "scenario " << scenario << " case " << i << ": the early-out says " << r[1]
                              << ", the filter gives " << r[0] << " (uv " << cases[i].A[0] << ", "
                              << cases[i].A[1] << ", depth " << cases[i].A[2] << ")";
        }
    }
    RecordProperty("verdicts", verdicts);
    RecordProperty("planeTermVerdicts", planeTermVerdicts);
    RecordProperty("tieVerdicts", tieVerdicts);
    RecordProperty("narrowCapVerdicts", narrowCapVerdicts);
    EXPECT_EQ(mismatches, 0);
    EXPECT_GE(planeTermVerdicts, 1024) << "the plane-term fields reach the shadowed proof";
    EXPECT_GE(tieVerdicts, 500) << "the receivers at a caster's depth reach the proofs";
    EXPECT_GE(narrowCapVerdicts, 300) << "the one-texel kernels reach the proofs";
}

// The search a pixel quad shares (shadow_quad_search.glsl) against today's per-pixel search on one scene: a wall, a
// fence one texel wide and a post on flat ground, seen by 32 x 32 pixels half a texel apart with GE_PoissonRotation's
// screen rotation. The shared form stays as close to today's filter as today's own filter one texel over.
TEST_F(ShadowPcssDecisionTest, QuadSharedSearchStaysAsCloseAsAOneTexelShift)
{
    auto setup = std::make_unique<PcssProbeData>();
    setup->Meta = {0u, 2u, 5u, 16u};
    setup->FieldParams = {100.0f, 0.01f, 0.05f, 0.5f};
    setup->QueryParams = {Engine::Renderer::ShadowMinMaxPyramid::kQueryMarginTexels, 0.0f, 0.0f, 0.0f};
    const float capTexels = 10.0f;
    setup->Depth.fill(0.3f);
    const auto raise = [&setup](int x0, int y0, int x1, int y1, float height)
    {
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x)
                setup->Depth[static_cast<size_t>(y * kFieldSize + x)] = height;
    };
    raise(17, 15, 27, 18, 0.55f); // a wall
    raise(29, 8, 30, 32, 0.45f);  // a fence one texel wide
    raise(21, 23, 23, 25, 0.7f);  // a post

    // Case 4q + k is pixel k of quad q in quad-index order: top left, top right, bottom left, bottom right.
    constexpr int kPixels = 32;
    constexpr int kPixelsPerTexel = 2;
    const auto pixelOf = [](size_t index)
    {
        const int quad = static_cast<int>(index / 4);
        const int corner = static_cast<int>(index % 4);
        return std::array<int, 2>{2 * (quad % (kPixels / 2)) + (corner & 1),
                                  2 * (quad / (kPixels / 2)) + (corner >> 1)};
    };
    const auto fract = [](float x) { return x - std::floor(x); };
    std::vector<PcssProbeCase> cases;
    for (size_t index = 0; index < kPixels * kPixels; ++index)
    {
        const std::array<int, 2> pixel = pixelOf(index);
        const float texelU = 16.0f + static_cast<float>(pixel[0]) / kPixelsPerTexel;
        const float texelV = 12.0f + static_cast<float>(pixel[1]) / kPixelsPerTexel;
        const size_t texel = static_cast<size_t>(static_cast<int>(texelV) * kFieldSize + static_cast<int>(texelU));
        const float surface = setup->Depth[texel];
        // GE_PoissonRotation's screen key at the pixel centre.
        const float key = (static_cast<float>(pixel[0]) + 0.5f) * 0.06711056f +
                          (static_cast<float>(pixel[1]) + 0.5f) * 0.00583715f;
        const float angle = fract(52.9829189f * fract(key)) * 6.2831853f;
        cases.push_back({{texelU / kFieldSize, texelV / kFieldSize, surface + 0.001f, angle},
                         {0.0f, 0.0f, capTexels, static_cast<float>(PcssProbeOp::QuadSharedSearch)}});
    }
    const auto results = EvaluateAll(cases, *setup);
    ASSERT_EQ(results.size(), cases.size());

    std::array<std::array<float, kPixels>, kPixels> today{};
    std::array<std::array<float, kPixels>, kPixels> quadShared{};
    int misplacedLanes = 0;
    int sharedFoundNone = 0;
    int sharedByFour = 0;
    int aloneDiffers = 0;
    for (size_t index = 0; index < results.size(); ++index)
    {
        const std::array<int, 2> pixel = pixelOf(index);
        today[pixel[1]][pixel[0]] = results[index][0];
        quadShared[pixel[1]][pixel[0]] = results[index][1];
        misplacedLanes += static_cast<int>(results[index][2]) % 4 != static_cast<int>(index % 4) ? 1 : 0;
        sharedByFour += results[index][3] == 4.0f ? 1 : 0;
        const bool alone = results[index][3] == 1.0f;
        sharedFoundNone += (!alone && results[index][2] >= 4.0f) ? 1 : 0;
        aloneDiffers += (alone && std::abs(results[index][1] - results[index][0]) > 1e-6f) ? 1 : 0;
    }
    ASSERT_EQ(misplacedLanes, 0) << "the probe's invocations do not run its cases as quads";

    // Root mean square and largest difference over the pixels that have a pixel one texel to their right. The mean
    // is not the measure: a 4-tap search moves the mean as little as a one-texel shift does, but not the square.
    double sharedSquares = 0.0;
    double shiftSquares = 0.0;
    float sharedMax = 0.0f;
    float shiftMax = 0.0f;
    for (int y = 0; y < kPixels; ++y)
    {
        for (int x = 0; x + kPixelsPerTexel < kPixels; ++x)
        {
            const float sharedDiff = std::abs(quadShared[y][x] - today[y][x]);
            const float shiftDiff = std::abs(today[y][x + kPixelsPerTexel] - today[y][x]);
            sharedSquares += sharedDiff * sharedDiff;
            shiftSquares += shiftDiff * shiftDiff;
            sharedMax = std::max(sharedMax, sharedDiff);
            shiftMax = std::max(shiftMax, shiftDiff);
        }
    }
    const double compared = static_cast<double>(kPixels * (kPixels - kPixelsPerTexel));
    const double sharedRms = std::sqrt(sharedSquares / compared);
    const double shiftRms = std::sqrt(shiftSquares / compared);
    RecordProperty("sharedByFour", sharedByFour);
    RecordProperty("sharedFoundNone", sharedFoundNone);
    RecordProperty("sharedRms", std::to_string(sharedRms));
    RecordProperty("shiftRms", std::to_string(shiftRms));
    RecordProperty("sharedMax", std::to_string(sharedMax));
    RecordProperty("shiftMax", std::to_string(shiftMax));
    EXPECT_GT(sharedByFour, 0) << "the scene has quads whose four lanes share one search";
    EXPECT_EQ(aloneDiffers, 0) << "a lane alone runs today's search";
    EXPECT_GT(sharedFoundNone, 0) << "the scene has shared sets that find no blocker";
    // RMS against today's per-pixel search on the same pixels. The shared form (one rotation per set) reads 0.052
    // here, and each lane at its own rotation 0.072. The bound keeps a quarter above the shared form.
    constexpr double kSharedRmsBound = 0.065;
    EXPECT_LE(sharedRms, std::min(shiftRms, kSharedRmsBound))
        << "the shared search moves the shadow more than a one-texel shift does";
    EXPECT_LE(sharedMax, shiftMax) << "the shared search moves a pixel more than a one-texel shift does";
}

// Only the lanes that run and need a search share it. Quad 0 has a lit lane at quad index 1; the next quad is cut
// short by the end of the cases. The searching lanes see one receiver with one rotation, so they share today's taps.
TEST_F(ShadowPcssDecisionTest, QuadSharedSearchCountsOnlyTheLanesThatRunAndSearch)
{
    auto setup = std::make_unique<PcssProbeData>();
    setup->Meta = {0u, 2u, 5u, 16u};
    setup->FieldParams = {100.0f, 0.01f, 0.05f, 0.5f};
    setup->QueryParams = {Engine::Renderer::ShadowMinMaxPyramid::kQueryMarginTexels, 0.0f, 0.0f, 0.0f};
    setup->Depth.fill(0.3f);
    for (int y = 12; y < 21; ++y)
        for (int x = 7; x < 27; ++x)
            setup->Depth[static_cast<size_t>(y * kFieldSize + x)] = 0.45f + 0.01f * static_cast<float>(x - 17);
    const float op = static_cast<float>(PcssProbeOp::QuadSharedSearch);
    const PcssProbeCase besideTheWall{{27.0f / kFieldSize, 16.5f / kFieldSize, 0.301f, 0.7f}, {0.0f, 0.0f, 10.0f, op}};
    const PcssProbeCase farFromIt{{5.5f / kFieldSize, 50.5f / kFieldSize, 0.301f, 0.7f}, {0.0f, 0.0f, 10.0f, op}};
    for (size_t running = 5; running <= 7; ++running)
    {
        std::vector<PcssProbeCase> cases(running, besideTheWall);
        cases[1] = farFromIt;
        const auto results = EvaluateAll(cases, *setup);
        ASSERT_EQ(results.size(), running);
        for (size_t lane = 0; lane < running; ++lane)
        {
            const float sharing = lane == 1 ? 0.0f : (lane < 4 ? 3.0f : static_cast<float>(running - 4));
            EXPECT_EQ(results[lane][3], sharing) << running << " cases, lane " << lane;
            EXPECT_NEAR(results[lane][1], results[lane][0], 1e-5f) << running << " cases, lane " << lane;
        }
    }
}

// The soft filter keys the shared search by cascade. At a cascade seam two lanes of a quad search one map and two
// another, and each pair shares only its own search. The pairs sit at the two ends of one sloped wall, so a search
// shared across the seam mixes their blockers.
TEST_F(ShadowPcssDecisionTest, QuadSharedSearchStaysWithinACascade)
{
    auto setup = std::make_unique<PcssProbeData>();
    setup->Meta = {0u, 2u, 5u, 16u};
    setup->FieldParams = {100.0f, 0.01f, 0.05f, 0.5f};
    setup->QueryParams = {Engine::Renderer::ShadowMinMaxPyramid::kQueryMarginTexels, 0.0f, 0.0f, 0.0f};
    setup->Depth.fill(0.3f);
    for (int y = 12; y < 21; ++y)
        for (int x = 7; x < 27; ++x)
            setup->Depth[static_cast<size_t>(y * kFieldSize + x)] = 0.45f + 0.01f * static_cast<float>(x - 17);
    const float op = static_cast<float>(PcssProbeOp::QuadSharedSearch);
    const PcssProbeCase rightOfTheWall{{27.0f / kFieldSize, 16.5f / kFieldSize, 0.301f, 0.7f}, {0.0f, 0.0f, 10.0f, op},
                                       {0.0f, 0.0f, 0.0f, 0.0f}};
    const PcssProbeCase leftOfTheWall{{6.0f / kFieldSize, 16.5f / kFieldSize, 0.301f, 0.7f}, {0.0f, 0.0f, 10.0f, op},
                                      {1.0f, 0.0f, 0.0f, 0.0f}};
    const auto results = EvaluateAll({rightOfTheWall, rightOfTheWall, leftOfTheWall, leftOfTheWall}, *setup);
    ASSERT_EQ(results.size(), 4u);
    for (size_t lane = 0; lane < results.size(); ++lane)
    {
        EXPECT_EQ(results[lane][3], 2.0f) << "lane " << lane << " shares its search with the lane on its cascade";
        EXPECT_NEAR(results[lane][1], results[lane][0], 1e-5f) << "lane " << lane;
    }
}

// A device can leave a helper lane out of the subgroup's ballot (Vulkan, without maximal reconvergence). That lane's
// mask still holds it, so its search has a tap step of 1 or more; the other lanes share without it. Quads 0 to 3 leave
// out quad index 0 to 3 on one search key; quads 4 to 7 do the same with the left-out lane alone on its key.
TEST_F(ShadowPcssDecisionTest, QuadSearchLanesHoldTheLaneTheBallotLeavesOut)
{
    std::vector<PcssProbeCase> cases;
    std::vector<uint32_t> expected;
    for (uint32_t quad = 0; quad < 8; ++quad)
    {
        const uint32_t leftOut = quad % 4;
        const auto keyOf = [quad, leftOut](uint32_t quadIndex)
        { return (quad >= 4 && quadIndex == leftOut) ? 1u : 0u; };
        for (uint32_t lane = 0; lane < 4; ++lane)
        {
            cases.push_back(OpCase(PcssProbeOp::QuadSearchLanesAmong,
                                   {static_cast<float>(leftOut), static_cast<float>(keyOf(lane)), 0.0f, 0.0f}));
            uint32_t sameKey = 0;
            for (uint32_t other = 0; other < 4; ++other)
                sameKey |= keyOf(other) == keyOf(lane) ? 1u << other : 0u;
            expected.push_back(lane == leftOut ? sameKey : sameKey & ~(1u << leftOut));
        }
    }
    const auto results = EvaluateAll(cases, *std::make_unique<PcssProbeData>());
    ASSERT_EQ(results.size(), cases.size());
    for (size_t index = 0; index < results.size(); ++index)
    {
        ASSERT_EQ(static_cast<size_t>(results[index][1]), index % 4)
            << "the probe's invocations do not run its cases as quads";
        EXPECT_EQ(static_cast<uint32_t>(results[index][0]), expected[index])
            << "quad " << index / 4 << ", lane " << index % 4;
    }
}

// The search shares the average depth. A blocker in one lane can widen a neighbor's filter even
// when neither lane alone could reach a second texel. Other cascades keep their own bounds.
TEST_F(ShadowPcssDecisionTest, MinimumFilterNeedsTheBoundsOfEveryLaneSharingTheSearch)
{
    auto setup = std::make_unique<PcssProbeData>();
    setup->FieldParams = {100.0f, 0.1f, 1.0f, 4.0f}; // a depth difference of 0.1 reaches one texel
    for (size_t i = 0; i < setup->Depth.size(); ++i)
        setup->Depth[i] = (i % kFieldSize < kFieldSize / 2) ? 0.25f : 0.75f;
    constexpr auto op = PcssProbeOp::QuadMinimumFilter;
    const auto low = OpCase(op, {0.25f, 0.20f, 0, 4});
    const auto high = OpCase(op, {0.75f, 0.70f, 0, 4});
    const auto other = OpCase(op, {0.75f, 0.70f, 1, 4});
    const auto unknown = OpCase(op, {1.0e30f, 0.20f, 0, 4});
    const auto boundary = OpCase(op, {0.30f, 0.20f, 0, 4});
    const auto capped = OpCase(op, {1.0e30f, 0.20f, 2, 1}, 1.0f);
    const auto widerDisk = OpCase(op, {0.25f, 0.20f, 3, 4}, 1.0f);
    const std::vector<PcssProbeCase> cases = {low, high, low, low, low, other, low, other,
                                              low, low, unknown, low, boundary, capped, widerDisk};
    const std::array<float, 15> expectedReads = {4, 4, 4, 4, 0, 0, 0, 0, 4, 4, 4, 4, 16, 0, 16};
    const auto results = EvaluateAll(cases, *setup);
    ASSERT_EQ(results.size(), expectedReads.size());
    EXPECT_GT(results[0][3], 1.0f) << "the high neighbor widens the first receiver's filter";
    for (size_t i = 0; i < results.size(); ++i)
    {
        ASSERT_EQ(results[i][1], static_cast<float>(i % 4)) << "probe lane " << i;
        EXPECT_EQ(results[i][0], expectedReads[i]) << "case " << i;
        EXPECT_EQ(results[i][2], results[i][3]) << "filter width in case " << i;
    }
}
