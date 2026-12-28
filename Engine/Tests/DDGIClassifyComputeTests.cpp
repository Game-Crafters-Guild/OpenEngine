// Dispatch the shipped software classify kernel. Classification owns the
// probe-cell history reset: a probe whose activity changes enters a different
// lighting domain, so the kernel must unstamp its cell record and every later
// blend pass then discards the probe's accumulated history. It also decides
// which probes are inside a solid and moves them out, and only those.
#include <gtest/gtest.h>

#include "DDGIShippedKernel.h"
#include "Mathematics/Vector3.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "SceneBvh/MeshGeometryView.h"
#include "SceneBvh/ThreadedBvh.h"
#include "SceneBvh/ThreadedBvhBuilder.h"
#include "SceneBvh/ThreadedBvhPool.h"
#include "SceneBvh/TlasPacker.h"
#include "SceneBvh/UberMaterial.h"
#include "TestDeviceHelper.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <vector>

using namespace GameEngine::Rendering;
using GameEngine::Mathematics::Vector3;

namespace
{
using Vec4 = std::array<float, 4>;

// Mirrors GE_DDGI_PROBE_CELL_UNSTAMPED in Includes/ddgi_common.glsl.
constexpr float kUnstampedCell = -1.0e30f;
constexpr uint32_t kProbeCount = 8;  // a 2x2x2 grid

// The one-probe grid of the scene tests: the probe stands at (1, 1, 1) and the
// cell is 1 m, so the kernel traces 2 m, wants 0.2 m of clearance and moves a
// probe by at most 0.45 m.
const Vector3 kProbe(1.0f, 1.0f, 1.0f);
constexpr float kSceneCell = 1.0f;
constexpr int kTicks = 4;
// The kernel turns its 32-ray set by the frame index; the far-side tests read the first tick of each turn.
constexpr uint32_t kRotations = 16;

// One surface of a test scene: triangles in world space, three vertices each.
struct Surface
{
    std::vector<float> Positions;
    bool DoubleSided = false;
};

// Appends a rectangle around `center` spanned by the unit axes u and v. Its
// front face looks along cross(u, v).
void AddQuad(Surface& surface, const Vector3& center, const Vector3& u, float halfU, const Vector3& v, float halfV)
{
    const Vector3 corners[4] = {center - u * halfU - v * halfV, center + u * halfU - v * halfV,
                                center + u * halfU + v * halfV, center - u * halfU + v * halfV};
    for (const int corner : {0, 1, 2, 0, 2, 3})
        surface.Positions.insert(surface.Positions.end(),
                                 {corners[corner].x, corners[corner].y, corners[corner].z});
}

// Three unit axes with cross(axes[1], axes[2]) = axes[0].
using Axes = std::array<Vector3, 3>;
const Axes kWorldAxes{Vector3(1, 0, 0), Vector3(0, 1, 0), Vector3(0, 0, 1)};

// Axes whose first axis is `normal`. The kernel's 32-ray set at tick 0 is fixed, so a tilt
// sets which ray comes closest to a surface's normal.
Axes AxesAround(const Vector3& normal)
{
    const Vector3 first = normal.Normalize();
    const Vector3 second = Vector3::Cross(Vector3(0, 1, 0), first).Normalize();
    return {first, second, Vector3::Cross(first, second)};
}

// A closed box along `axes`, `half` its half extent along each axis, front faces outward.
Surface MakeBox(const Vector3& center, const Axes& axes, const Vector3& half, bool doubleSided)
{
    const Vector3& x = axes[0];
    const Vector3& y = axes[1];
    const Vector3& z = axes[2];
    Surface box;
    box.DoubleSided = doubleSided;
    AddQuad(box, center + x * half.x, y, half.y, z, half.z);
    AddQuad(box, center - x * half.x, z, half.z, y, half.y);
    AddQuad(box, center + y * half.y, z, half.z, x, half.x);
    AddQuad(box, center - y * half.y, x, half.x, z, half.z);
    AddQuad(box, center + z * half.z, x, half.x, y, half.y);
    AddQuad(box, center - z * half.z, y, half.y, x, half.x);
    return box;
}

// A large double-sided sheet `distance` from the probe along `normal`, its front face looking away
// from the probe, so every hit of the probe's rays is a back face.
Surface MakeSheetBeyondProbe(const Vector3& normal, float distance)
{
    const Axes axes = AxesAround(normal);
    Surface sheet;
    sheet.DoubleSided = true;
    AddQuad(sheet, kProbe + axes[0] * distance, axes[1], 3.0f, axes[2], 3.0f);
    return sheet;
}

// The 6-cell closed double-sided box of the far-side tests, its top face `depthUnderTop` above the probe.
Surface MakeThickBoxUnderTop(float depthUnderTop)
{
    constexpr float kHalf = 3.0f;
    return MakeBox(kProbe - Vector3(0, kHalf - depthUnderTop, 0), kWorldAxes, Vector3(kHalf, kHalf, kHalf), true);
}

// A wide level sheet at height `y` whose front face looks up (+Y), as ground or a floor.
Surface MakeLevelSheet(float y, bool doubleSided)
{
    Surface sheet;
    sheet.DoubleSided = doubleSided;
    AddQuad(sheet, Vector3(kProbe.x, y, kProbe.z), Vector3(0, 0, 1), 10.0f, Vector3(1, 0, 0), 10.0f);
    return sheet;
}

// The relocation offset of a probe state record (xyz = offset, w = active).
Vector3 OffsetOf(const Vec4& state)
{
    return Vector3(state[0], state[1], state[2]);
}

class DDGIClassifyComputeTest : public ::testing::Test
{
  protected:
    // std140 layout of ddgi_classify_sw.comp's DDGIClassifyParams.
    struct Params
    {
        Vec4 GridMinWS{0, 0, 0, 0};
        Vec4 GridSizeWS{2, 2, 2, 0};
        std::array<int32_t, 4> ProbeCount{2, 2, 2, static_cast<int32_t>(kProbeCount)};
        Vec4 Params0{2, 0, 0, 0};  // x = minimum cell size
        std::array<uint32_t, 4> Dispatch0{0, kProbeCount, 0, 0};
        std::array<int32_t, 4> GridMinCell{0, 0, 0, 0};
        std::array<uint32_t, 4> SwScene{0, 0, 0, 0};  // x = 0: no TLAS nodes, every ray misses
    };

    void SetUp() override
    {
        device = CreateVulkanDeviceFast();
        if (!device)
            GTEST_SKIP() << "No Vulkan device available";
        std::string error;
        ASSERT_TRUE(LoadDDGIShippedKernel(*device, "ddgi_classify_sw", kernel, error)) << error;
    }

    void TearDown() override
    {
        if (!device)
            return;
        device->WaitForIdle();
        for (auto buffer : buffers)
            device->DestroyBuffer(buffer);
    }

    BufferHandle MakeBuffer(const void* data, size_t bytes, bool uniform)
    {
        BufferDesc desc{};
        desc.size = bytes;
        desc.usage = static_cast<uint32_t>(uniform ? BufferUsage::Uniform : BufferUsage::Storage);
        desc.memoryUsage = uniform ? BufferMemoryUsage::Upload : BufferMemoryUsage::Readback;
        desc.debugName = "DDGI.ClassifyRegression.Buffer";
        const auto buffer = device->CreateBuffer(desc);
        buffers.push_back(buffer);
        if (auto* mapped = buffer.IsValid() ? device->MapBuffer(buffer) : nullptr)
        {
            std::memcpy(mapped, data, bytes);
            device->UnmapBuffer(buffer);
        }
        else
            ADD_FAILURE() << "Could not create or map a test buffer";
        return buffer;
    }

    void Bind(DescriptorSetHandle set, const char* name, BufferHandle buffer, size_t bytes, bool uniform = false)
    {
        const uint32_t binding = kernel.Binding(name);
        ASSERT_NE(binding, DDGIShippedKernel::kMissingBinding) << "ddgi_classify_sw declares no " << name;
        if (uniform)
            device->UpdateBufferBinding(set, binding, buffer, 0, bytes);
        else
            device->UpdateStorageBufferBinding(set, binding, buffer, 0, bytes);
    }

    std::vector<Vec4> Readback(BufferHandle buffer, size_t count)
    {
        std::vector<Vec4> values(count);
        const auto* mapped = device->MapBuffer(buffer);
        if (!mapped)
        {
            ADD_FAILURE() << "Could not map a readback buffer";
            return values;
        }
        std::memcpy(values.data(), mapped, values.size() * sizeof(Vec4));
        device->UnmapBuffer(buffer);
        return values;
    }

    void Dispatch(DescriptorSetHandle set, uint32_t probes)
    {
        auto commands = device->CreateCommandList(IDevice::QueueType::Graphics);
        commands->Begin();
        commands->SetPipeline(kernel.Pipeline);
        commands->BindDescriptorSet(0, set, kernel.Pipeline);
        commands->Dispatch(probes, 1, 1);
        commands->End();
        device->ExecuteCommandLists({commands.get()});
        device->WaitForIdle();
    }

    // Classifies every probe once in an empty scene. Returns the probe state
    // and cell records the kernel leaves behind.
    void Classify(const std::vector<Vec4>& state, const std::vector<Vec4>& cells)
    {
        const Params params{};
        const std::array<float, 4> unusedScene{};
        const auto uniform = MakeBuffer(&params, sizeof(params), true);
        const auto stateBuffer = MakeBuffer(state.data(), state.size() * sizeof(Vec4), false);
        const auto cellBuffer = MakeBuffer(cells.data(), cells.size() * sizeof(Vec4), false);
        const auto sceneBuffer = MakeBuffer(unusedScene.data(), sizeof(unusedScene), false);
        DescriptorSetDesc setDesc{};
        setDesc.layout = kernel.Layout;
        const auto set = device->CreateDescriptorSet(setDesc);
        Bind(set, "DDGIParams", uniform, sizeof(params), true);
        Bind(set, "DDGIProbeState", stateBuffer, state.size() * sizeof(Vec4));
        Bind(set, "DDGIProbeCellRW", cellBuffer, cells.size() * sizeof(Vec4));
        for (const char* scene : {"DDGISwPackedScene", "DDGISwNodes", "DDGISwTriangleIndices", "DDGISwVertexData"})
            Bind(set, scene, sceneBuffer, sizeof(unusedScene));
        Dispatch(set, kProbeCount);
        stateResult = Readback(stateBuffer, kProbeCount);
        cellResult = Readback(cellBuffer, kProbeCount);
    }

    // Classifies the probe at kProbe kTicks times in a scene built the way
    // DDGISceneService builds it, with the ray set turned by `rotation`. Returns the probe state after each tick.
    std::vector<Vec4> ClassifyProbeInScene(const std::vector<Surface>& surfaces, uint32_t rotation = 0)
    {
        using namespace GameEngine::SceneBvh;
        std::vector<ThreadedBvh> bvhs;
        for (const Surface& surface : surfaces)
            bvhs.push_back(ThreadedBvhBuilder::Build(MeshGeometryView{surface.Positions, {}, {}, {}, {}}));
        const std::vector<uint32_t> materialSlots(surfaces.size(), 0u);
        const PooledThreadedBvh pooled = PoolThreadedBvhs(bvhs, materialSlots);
        std::vector<TlasInstance> instances(surfaces.size());
        for (size_t i = 0; i < surfaces.size(); ++i)
        {
            instances[i].LocalBounds = bvhs[i].LocalBounds;
            instances[i].BlasRoot = pooled.Ranges[i].NodeBegin;
            instances[i].BlasEnd = pooled.Ranges[i].NodeEnd;
            instances[i].DoubleSided = surfaces[i].DoubleSided;
        }
        const UberMaterial material{};
        const PackedTlas packed = TlasPacker::Pack({&material, 1}, instances);
        EXPECT_FALSE(packed.IsEmpty());

        Params params{};
        params.GridMinWS = {kProbe.x - 1.0f, kProbe.y - 1.0f, kProbe.z - 1.0f, 0};
        params.GridSizeWS = {2, 2, 2, 0};
        params.ProbeCount = {1, 1, 1, 1};
        params.Params0 = {kSceneCell, 0, 0, 0};
        params.Dispatch0 = {0, 1, rotation, 0};
        params.SwScene = {packed.TlasNodeCount, packed.InstanceBase, packed.TlasBase, 0};
        // An active probe on its lattice point, its cell stamped (GE_DDGIProbeCellId: the min corner in whole cells).
        const Vec4 state{0, 0, 0, 1};
        const Vec4 cell{0, 0, 0, 0};
        const auto uniform = MakeBuffer(&params, sizeof(params), true);
        const auto stateBuffer = MakeBuffer(&state, sizeof(state), false);
        const auto cellBuffer = MakeBuffer(&cell, sizeof(cell), false);
        const auto packedBuffer = MakeBuffer(packed.Buffer.data(), packed.Buffer.size() * sizeof(float), false);
        const auto nodeBuffer = MakeBuffer(pooled.Nodes.data(), pooled.Nodes.size() * sizeof(uint32_t), false);
        const auto indexBuffer =
            MakeBuffer(pooled.TriangleIndices.data(), pooled.TriangleIndices.size() * sizeof(uint32_t), false);
        const auto vertexBuffer = MakeBuffer(pooled.VertexData.data(), pooled.VertexData.size() * sizeof(float), false);
        DescriptorSetDesc setDesc{};
        setDesc.layout = kernel.Layout;
        const auto set = device->CreateDescriptorSet(setDesc);
        Bind(set, "DDGIParams", uniform, sizeof(params), true);
        Bind(set, "DDGIProbeState", stateBuffer, sizeof(state));
        Bind(set, "DDGIProbeCellRW", cellBuffer, sizeof(cell));
        Bind(set, "DDGISwPackedScene", packedBuffer, packed.Buffer.size() * sizeof(float));
        Bind(set, "DDGISwNodes", nodeBuffer, pooled.Nodes.size() * sizeof(uint32_t));
        Bind(set, "DDGISwTriangleIndices", indexBuffer, pooled.TriangleIndices.size() * sizeof(uint32_t));
        Bind(set, "DDGISwVertexData", vertexBuffer, pooled.VertexData.size() * sizeof(float));
        std::vector<Vec4> ticks;
        for (int tick = 0; tick < kTicks; ++tick)
        {
            // The blend pass stamps the cell after every classify tick; a probe
            // whose activity changed was unstamped and would start the tick fresh.
            if (auto* mapped = device->MapBuffer(cellBuffer))
            {
                std::memcpy(mapped, &cell, sizeof(cell));
                device->UnmapBuffer(cellBuffer);
            }
            Dispatch(set, 1);
            ticks.push_back(Readback(stateBuffer, 1)[0]);
        }
        return ticks;
    }

    // The number of ray-set rotations, of kRotations, in which the first classify tick buries the probe.
    uint32_t BuriedRotations(const std::vector<Surface>& surfaces)
    {
        uint32_t buried = 0;
        for (uint32_t rotation = 0; rotation < kRotations; ++rotation)
            buried += ClassifyProbeInScene(surfaces, rotation).front()[3] == 0.0f ? 1u : 0u;
        return buried;
    }

    std::unique_ptr<IDevice> device;
    DDGIShippedKernel kernel;
    std::vector<BufferHandle> buffers;
    std::vector<Vec4> stateResult;
    std::vector<Vec4> cellResult;
};

TEST_F(DDGIClassifyComputeTest, ActivationUnstampsTheCellWhileAStableProbeKeepsIt)
{
    // Probes 0-3 were inactive and probes 4-7 active. With nothing to hit,
    // every probe classifies as free space, so only the first four change
    // activity. All cells carry their own stamp, as the blend pass leaves them.
    std::vector<Vec4> state(kProbeCount);
    std::vector<Vec4> cells(kProbeCount);
    for (uint32_t probe = 0; probe < kProbeCount; ++probe)
    {
        state[probe] = {0, 0, 0, probe < 4 ? 0.0f : 1.0f};
        cells[probe] = {float(probe % 2), float((probe / 2) % 2), float(probe / 4), 0};
    }
    Classify(state, cells);
    ASSERT_EQ(stateResult.size(), kProbeCount);
    ASSERT_EQ(cellResult.size(), kProbeCount);
    for (uint32_t probe = 0; probe < kProbeCount; ++probe)
    {
        SCOPED_TRACE(::testing::Message() << "probe " << probe);
        EXPECT_FLOAT_EQ(stateResult[probe][3], 1.0f);
        if (probe < 4)
        {
            EXPECT_EQ(cellResult[probe], (Vec4{kUnstampedCell, kUnstampedCell, kUnstampedCell, 1.0f}));
        }
        else
        {
            EXPECT_EQ(cellResult[probe], cells[probe]);
        }
    }
}

// A one-sided wall of a room: a double-sided sheet whose front looks into the
// lit room (+X). The probe stands 0.27 m outside it, behind its back face. It
// is outside, so it stays on its own side and keeps lighting the outside.
TEST_F(DDGIClassifyComputeTest, ProbeBehindADoubleSidedSheetStaysOnItsSide)
{
    Surface sheet;
    sheet.DoubleSided = true;
    AddQuad(sheet, kProbe + Vector3(0.27f, 0, 0), Vector3(0, 1, 0), 3.0f, Vector3(0, 0, 1), 3.0f);
    const std::vector<Vec4> ticks = ClassifyProbeInScene({sheet});
    ASSERT_EQ(ticks.size(), static_cast<size_t>(kTicks));
    for (int tick = 0; tick < kTicks; ++tick)
    {
        SCOPED_TRACE(::testing::Message() << "tick " << tick);
        EXPECT_LT(ticks[tick][0], 0.27f) << "the probe moved through the sheet";
        EXPECT_NEAR(OffsetOf(ticks[tick]).Length(), 0.0f, 1.0e-6f);
        EXPECT_FLOAT_EQ(ticks[tick][3], 1.0f) << "the probe outside the sheet went inactive";
    }
}

// A probe inside a closed solid is buried: it goes inactive and steps out
// through the nearest face, whether the solid's material is single-sided or
// double-sided. Once out it is active again.
TEST_F(DDGIClassifyComputeTest, ProbeInsideAClosedBoxLeavesItForEitherSidedness)
{
    constexpr float kHalf = 0.2f;
    for (const bool doubleSided : {false, true})
    {
        SCOPED_TRACE(::testing::Message() << (doubleSided ? "double-sided" : "single-sided"));
        const std::vector<Vec4> ticks =
            ClassifyProbeInScene({MakeBox(kProbe, kWorldAxes, Vector3(kHalf, kHalf, kHalf), doubleSided)});
        ASSERT_EQ(ticks.size(), static_cast<size_t>(kTicks));
        EXPECT_FLOAT_EQ(ticks[0][3], 0.0f) << "the probe inside the box was not buried";
        const Vec4& last = ticks.back();
        const float outside = std::max({std::fabs(last[0]), std::fabs(last[1]), std::fabs(last[2])});
        EXPECT_GT(outside, kHalf) << "the probe did not leave the box";
        EXPECT_FLOAT_EQ(last[3], 1.0f) << "the probe outside the box stayed inactive";
    }
}

// A probe closer than the clearance (0.2 cell) behind a lone double-sided sheet does not step away:
// every hit lies on the sheet's side of the probe, so no ray opposes the crowding one. It stays on
// its lattice point, active.
TEST_F(DDGIClassifyComputeTest, ProbeInsideTheClearanceBehindADoubleSidedSheetStaysWhereItIs)
{
    const std::vector<Vec4> ticks = ClassifyProbeInScene({MakeSheetBeyondProbe(Vector3(1, 0, 0), 0.12f)});
    ASSERT_EQ(ticks.size(), static_cast<size_t>(kTicks));
    for (int tick = 0; tick < kTicks; ++tick)
    {
        SCOPED_TRACE(::testing::Message() << "tick " << tick);
        EXPECT_NEAR(OffsetOf(ticks[tick]).Length(), 0.0f, 1.0e-6f) << "the probe moved";
        EXPECT_FLOAT_EQ(ticks[tick][3], 1.0f) << "the probe behind the sheet went inactive";
    }
}

// The sheet side of GE_DDGI_CLASSIFY_ENCLOSED_COS. Tilted so the closest of the 32 rays is off the
// sheet's normal, a sheet 0.05 cell away puts back-face hits about 108 degrees from the closest one.
// That is a sheet seen from behind, not an enclosure: the probe stays behind it, active.
TEST_F(DDGIClassifyComputeTest, ProbeJustBehindATiltedDoubleSidedSheetStaysOnItsSide)
{
    const Vector3 normal = Vector3(1, 0, 1).Normalize();
    constexpr float kDistance = 0.05f;
    const std::vector<Vec4> ticks = ClassifyProbeInScene({MakeSheetBeyondProbe(normal, kDistance)});
    ASSERT_EQ(ticks.size(), static_cast<size_t>(kTicks));
    for (int tick = 0; tick < kTicks; ++tick)
    {
        SCOPED_TRACE(::testing::Message() << "tick " << tick);
        EXPECT_LT(Vector3::Dot(OffsetOf(ticks[tick]), normal), kDistance) << "the probe moved through the sheet";
        EXPECT_FLOAT_EQ(ticks[tick][3], 1.0f) << "the probe behind the sheet went inactive";
    }
}

// The shell side of GE_DDGI_CLASSIFY_ENCLOSED_COS. A closed double-sided slab 1.5 cells thick,
// tilted, holds the probe 0.3 cell inside one face; its far face is about 157 degrees from the
// closest back-face hit. Back faces enclose the probe: it is buried and steps out through the near face.
TEST_F(DDGIClassifyComputeTest, ProbeInsideATiltedDoubleSidedSlabIsBuriedAndLeavesIt)
{
    const Axes axes = AxesAround(Vector3(-2, 0, 1));
    constexpr float kHalfThickness = 0.75f;
    constexpr float kInsideNearFace = 0.3f;
    const Surface slab = MakeBox(kProbe + axes[0] * (kHalfThickness - kInsideNearFace), axes,
                                 Vector3(kHalfThickness, 3.0f, 3.0f), true);
    const std::vector<Vec4> ticks = ClassifyProbeInScene({slab});
    ASSERT_EQ(ticks.size(), static_cast<size_t>(kTicks));
    EXPECT_FLOAT_EQ(ticks[0][3], 0.0f) << "the probe inside the slab was not buried";
    const Vec4& last = ticks.back();
    EXPECT_LT(Vector3::Dot(OffsetOf(last), axes[0]), -kInsideNearFace) << "the probe did not leave the slab";
    EXPECT_FLOAT_EQ(last[3], 1.0f) << "the probe outside the slab stayed inactive";
}

// Deep inside a thick closed double-sided solid, the short rays reach only the near face, so they do not show
// back faces on both sides. The far-side ray meets the far face from behind: the probe is inside. A probe
// 0.27 cell inside the -X face of a 6-cell double-sided box is buried and steps out through that face, as in a
// single-sided box.
TEST_F(DDGIClassifyComputeTest, ProbeNearTheFaceInsideAThickDoubleSidedBoxIsBuriedAndLeavesIt)
{
    constexpr float kHalf = 3.0f;
    constexpr float kInsideNearFace = 0.27f;
    const Surface box =
        MakeBox(kProbe + Vector3(kHalf - kInsideNearFace, 0, 0), kWorldAxes, Vector3(kHalf, kHalf, kHalf), true);
    const std::vector<Vec4> ticks = ClassifyProbeInScene({box});
    ASSERT_EQ(ticks.size(), static_cast<size_t>(kTicks));
    EXPECT_FLOAT_EQ(ticks[0][3], 0.0f) << "the probe inside the box was not buried";
    const Vec4& last = ticks.back();
    EXPECT_LT(last[0], -kInsideNearFace) << "the probe did not leave the box";
    EXPECT_FLOAT_EQ(last[3], 1.0f) << "the probe outside the box stayed inactive";
}

// The far-side ray counts only a back face. Behind a double-sided sheet, the far-side ray meets the front face of
// a single-sided box 4 cells away: that is open space with a solid in it, not an enclosure. The probe stays on its
// side of the sheet, active.
TEST_F(DDGIClassifyComputeTest, ProbeBehindADoubleSidedSheetWithAFarSolidBehindItStaysOnItsSide)
{
    constexpr float kSheetDistance = 0.27f;
    const Surface sheet = MakeSheetBeyondProbe(Vector3(1, 0, 0), kSheetDistance);
    const Surface farSolid = MakeBox(kProbe - Vector3(5.0f, 0, 0), kWorldAxes, Vector3(1, 1, 1), false);
    const std::vector<Vec4> ticks = ClassifyProbeInScene({sheet, farSolid});
    ASSERT_EQ(ticks.size(), static_cast<size_t>(kTicks));
    for (int tick = 0; tick < kTicks; ++tick)
    {
        SCOPED_TRACE(::testing::Message() << "tick " << tick);
        EXPECT_NEAR(OffsetOf(ticks[tick]).Length(), 0.0f, 1.0e-6f) << "the probe moved";
        EXPECT_FLOAT_EQ(ticks[tick][3], 1.0f) << "the probe behind the sheet went inactive";
    }
}

// Ground is a single-sided sheet whose back is the inside of the solid below
// it. A probe 0.27 m under it is buried and steps up through it.
TEST_F(DDGIClassifyComputeTest, ProbeUnderASingleSidedGroundSheetStepsUpThroughIt)
{
    Surface ground;
    AddQuad(ground, kProbe + Vector3(0, 0.27f, 0), Vector3(0, 0, 1), 3.0f, Vector3(1, 0, 0), 3.0f);
    const std::vector<Vec4> ticks = ClassifyProbeInScene({ground});
    ASSERT_EQ(ticks.size(), static_cast<size_t>(kTicks));
    EXPECT_FLOAT_EQ(ticks[0][3], 0.0f) << "the probe under the ground was not buried";
    EXPECT_GT(ticks.back()[1], 0.27f) << "the probe did not step up through the ground";
    EXPECT_FLOAT_EQ(ticks.back()[3], 1.0f) << "the probe above the ground stayed inactive";
}

// The far-side ray counts only instances that a short ray hit from behind. A probe 0.27 cell under the top of a
// 6-cell closed double-sided box is buried in every rotation: alone, and with a surface inside or under the box.
TEST_F(DDGIClassifyComputeTest, ProbeUnderTheTopOfAThickDoubleSidedBoxIsBuriedInEveryRotation)
{
    EXPECT_EQ(BuriedRotations({MakeThickBoxUnderTop(0.27f)}), kRotations);
}

TEST_F(DDGIClassifyComputeTest, ProbeInABoxSunkIntoTheGroundIsBuriedInEveryRotation)
{
    const Surface groundInsideTheBox = MakeLevelSheet(kProbe.y - 3.0f, false);
    EXPECT_EQ(BuriedRotations({MakeThickBoxUnderTop(0.27f), groundInsideTheBox}), kRotations);
}

// The ground top and the box bottom are one plane: the far-side ray meets both at the same distance.
TEST_F(DDGIClassifyComputeTest, ProbeInABoxFlushOnTheGroundIsBuriedInEveryRotationAndInstanceOrder)
{
    const Surface box = MakeThickBoxUnderTop(0.27f);
    const Surface ground = MakeLevelSheet(kProbe.y + 0.27f - 6.0f, false);
    EXPECT_EQ(BuriedRotations({box, ground}), kRotations) << "box first";
    EXPECT_EQ(BuriedRotations({ground, box}), kRotations) << "ground first";
}

TEST_F(DDGIClassifyComputeTest, ProbeInABoxCutByASheetFacingItIsBuriedInEveryRotation)
{
    const Surface cuttingSheet = MakeLevelSheet(kProbe.y - 2.5f, true);
    EXPECT_EQ(BuriedRotations({MakeThickBoxUnderTop(0.27f), cuttingSheet}), kRotations);
}

TEST_F(DDGIClassifyComputeTest, ProbeInABoxWithASolidPropBelowItIsBuriedInEveryRotation)
{
    const Surface prop = MakeBox(kProbe - Vector3(0, 3.0f, 0), kWorldAxes, Vector3(0.5f, 0.5f, 0.5f), false);
    EXPECT_EQ(BuriedRotations({MakeThickBoxUnderTop(0.27f), prop}), kRotations);
}

// The prop's top is 1 cell under the probe, in the short rays' reach, and they hit it only from the front.
TEST_F(DDGIClassifyComputeTest, ProbeInABoxWithASolidPropInReachBelowItIsBuriedInEveryRotation)
{
    const Surface prop = MakeBox(kProbe - Vector3(0, 1.5f, 0), kWorldAxes, Vector3(0.5f, 0.5f, 0.5f), false);
    EXPECT_EQ(BuriedRotations({MakeThickBoxUnderTop(0.27f), prop}), kRotations);
}

// A double-sided sheet cuts through the box 0.2 cell beside the probe, its back toward the probe, so its back face
// is the closest back-face hit. The box top 0.6 cell above is in the short rays' reach, so the box still counts.
TEST_F(DDGIClassifyComputeTest, ProbeNearTheTopOfABoxBesideACuttingSheetIsBuriedInEveryRotation)
{
    Surface cuttingSheet;
    cuttingSheet.DoubleSided = true;
    AddQuad(cuttingSheet, kProbe + Vector3(0.2f, 0, 0), Vector3(0, 1, 0), 2.0f, Vector3(0, 0, 1), 2.0f);
    EXPECT_EQ(BuriedRotations({MakeThickBoxUnderTop(0.6f), cuttingSheet}), kRotations);
}

// The same sheet, the probe 2.5 cells from every face of the box: no short ray reaches the box, so it stays active.
// No box surface inside the volume reads this probe: shading reads the 8 probes of the cell that holds the point.
TEST_F(DDGIClassifyComputeTest, ProbeDeepInABoxBesideACuttingSheetStaysActive)
{
    Surface cuttingSheet;
    cuttingSheet.DoubleSided = true;
    AddQuad(cuttingSheet, kProbe + Vector3(0.2f, 0, 0), Vector3(0, 1, 0), 2.0f, Vector3(0, 0, 1), 2.0f);
    EXPECT_EQ(BuriedRotations({MakeThickBoxUnderTop(2.5f), cuttingSheet}), 0u);
}

// A walkable room is a closed double-sided box. A probe 0.27 cell inside a wall is buried, as on a kernel that counts
// every back face, also with a single-sided prop on the far-side ray.
TEST_F(DDGIClassifyComputeTest, ProbeAtTheWallOfAClosedDoubleSidedRoomIsBuriedWithOrWithoutAProp)
{
    constexpr float kHalf = 4.0f;
    const Surface room =
        MakeBox(kProbe + Vector3(kHalf - 0.27f, 0, 0), kWorldAxes, Vector3(kHalf, kHalf, kHalf), true);
    const Surface prop = MakeBox(kProbe + Vector3(kHalf, 0, 0), kWorldAxes, Vector3(0.5f, 0.5f, 0.5f), false);
    EXPECT_EQ(BuriedRotations({room}), kRotations) << "empty room";
    EXPECT_EQ(BuriedRotations({room, prop}), kRotations) << "room with a prop";
}

// Behind a lone double-sided sheet the probe is in open space. A far surface that no short ray hit from behind does
// not enclose it: a sheet of either sidedness facing away, or a closed double-sided solid.
TEST_F(DDGIClassifyComputeTest, ProbeBehindADoubleSidedSheetIsNotEnclosedByAFarSurface)
{
    const Surface nearSheet = MakeSheetBeyondProbe(Vector3(1, 0, 0), 0.27f);
    for (const bool doubleSided : {false, true})
    {
        Surface farSheet;
        farSheet.DoubleSided = doubleSided;
        AddQuad(farSheet, kProbe - Vector3(5.0f, 0, 0), Vector3(0, 0, 1), 3.0f, Vector3(0, 1, 0), 3.0f);
        EXPECT_EQ(BuriedRotations({nearSheet, farSheet}), 0u)
            << (doubleSided ? "double-sided" : "single-sided") << " far sheet facing away";
    }
    const Surface farSolid = MakeBox(kProbe - Vector3(5.0f, 0, 0), kWorldAxes, Vector3(1, 1, 1), true);
    EXPECT_EQ(BuriedRotations({nearSheet, farSolid}), 0u) << "double-sided far solid";
}

}  // namespace
