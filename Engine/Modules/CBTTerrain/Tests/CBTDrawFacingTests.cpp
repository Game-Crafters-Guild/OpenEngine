// The terrain material culls back faces, so every facet, in the corner order the vertex modifier draws
// (CBT_DrawnCorner) and through the engine's camera and negative-height viewport, must be front-facing
// from outside the ground and back-facing from under it, at every depth and on every cube face.

#include <gtest/gtest.h>

#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "CBTTerrain/CBTInstance.h"
#include "CBTTerrain/CBTKernelSet.h"
#include "CBTTerrain/CBTLayout.h"
#include "CBTTerrain/CBTSphereRoots.h"
#include "GlslShim.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Core/CommandList.h"
#include "CBTTestHarness.h"

namespace
{
namespace Shader
{
using GameEngine::GlslShim::uint;
using GameEngine::GlslShim::vec3;
constexpr float GE_SECTOR_SIZE = static_cast<float>(GameEngine::Mathematics::kWorldSectorSize);
#include "CBTDrawnCornerExtracted.h"
} // namespace Shader

using namespace GameEngine::CBTTerrain;
using namespace GameEngine::CBTTerrain::Test;
using GameEngine::Mathematics::Matrix4x4;
using GameEngine::Mathematics::Vector2;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::Vector4;

constexpr uint32_t kVertexWordsPerSlot = sizeof(CBTVertexData) / 4u;
// Meta[3] of a vertex record: -1 on a planet facet, a texture index on a planar one. The vertex
// modifier tests it against the same bound.
constexpr uint32_t kMetaDomainWord = offsetof(CBTVertexData, Meta) / 4u + 3u;
constexpr float kPlanetTagBelow = -0.5f;
constexpr float kPlanetRadius = 500.0f;
constexpr float kViewportPixels = 1024.0f;

enum class Facing
{
    Front,
    Back,
};

struct Facet
{
    Vector3 Drawn[3]; // world corners in the order the draw emits them
};

// The live facets of `instance`, each with its corners in draw order.
std::vector<Facet> ReadDrawnFacets(CBTInstance& instance)
{
    const uint32_t slots = instance.GetPoolSize();
    const std::vector<uint32_t> heap = instance.DebugReadWords(CBTBinding::HeapID, slots * 2u);
    const std::vector<uint32_t> words = instance.DebugReadWords(CBTBinding::CurrentVertex, slots * kVertexWordsPerSlot);
    std::vector<Facet> facets;
    for (uint32_t slot = 0; slot < slots; ++slot)
    {
        if (heap[slot * 2u] == 0u && heap[slot * 2u + 1u] == 0u)
            continue;
        const float domainTag = std::bit_cast<float>(words[size_t(slot) * kVertexWordsPerSlot + kMetaDomainWord]);
        const bool planet = domainTag < kPlanetTagBelow;
        Facet facet;
        for (uint32_t corner = 0; corner < 3u; ++corner)
        {
            const GameEngine::Mathematics::WorldPosition world =
                ReadCornerWorld(words, slot, Shader::CBT_DrawnCorner(corner, planet));
            facet.Drawn[corner] =
                Vector3(static_cast<float>(world.X), static_cast<float>(world.Y), static_cast<float>(world.Z));
        }
        facets.push_back(facet);
    }
    return facets;
}

// The facing a Vulkan rasterizer gives `facet` for a camera at `eye` looking at `target`. The viewport
// has a negative height (VulkanCommandList.cpp), and the engine's front face on Vulkan is Clockwise
// (RenderServices.cpp): Vulkan's signed framebuffer area is negative for a clockwise facet.
Facing FacingFrom(const Facet& facet, const Vector3& eye, const Vector3& target, const Vector3& up)
{
    constexpr float kFovY = 1.0f;
    constexpr float kNear = 0.001f;
    constexpr float kFar = 100000.0f;
    const Matrix4x4 viewProj = GameEngine::Mathematics::MakePerspectiveLH_ZO_ReverseZ(kFovY, 1.0f, kNear, kFar) *
                               GameEngine::Mathematics::MakeLookAtLH(eye, target, up);
    Vector2 pixel[3];
    for (uint32_t corner = 0; corner < 3u; ++corner)
    {
        const Vector3& world = facet.Drawn[corner];
        const Vector4 clip = viewProj.Transform(Vector4(world.x, world.y, world.z, 1.0f));
        EXPECT_GT(clip.w, 0.0f) << "a corner is behind the camera";
        pixel[corner] = Vector2((clip.x / clip.w + 1.0f) * 0.5f * kViewportPixels,
                                kViewportPixels - (clip.y / clip.w + 1.0f) * 0.5f * kViewportPixels);
    }
    float area = 0.0f;
    for (uint32_t corner = 0; corner < 3u; ++corner)
    {
        const Vector2& from = pixel[corner];
        const Vector2& to = pixel[(corner + 1u) % 3u];
        area += from.x * to.y - to.x * from.y;
    }
    return -0.5f * area < 0.0f ? Facing::Front : Facing::Back;
}

Vector3 Centroid(const Facet& facet)
{
    return (facet.Drawn[0] + facet.Drawn[1] + facet.Drawn[2]) * (1.0f / 3.0f);
}

class CBTDrawFacingTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = MakeHeadlessDevice();
        if (!m_Device)
            GTEST_SKIP() << "no headless Vulkan device";
        if (!m_Device->GetCapabilities().supportsShaderInt64)
            GTEST_SKIP() << "device lacks shaderInt64";
        if (!m_KernelSet.Initialize(*m_Device, ShaderOutputDir()))
            GTEST_SKIP() << "cbt_kernels.comp.spv missing (glslc unavailable at build)";
    }
    void TearDown() override
    {
        m_KernelSet.Shutdown();
        if (m_Device)
            m_Device->Shutdown();
    }

    // Refines `focusRoot` to `targetDepth` with the depth-target metric, so the live set holds every
    // depth (both split parities) from the roots down.
    void Refine(CBTInstance& instance, uint32_t focusRoot, uint32_t targetDepth, const CBTFrameParams& params)
    {
        CBTClassifyDesc refine{};
        refine.Mode = kClassifyDepthTarget;
        refine.FocusRoot = focusRoot;
        refine.TargetDepth = targetDepth;
        for (uint32_t frame = 0; frame < 16u; ++frame)
        {
            auto cl = m_Device->CreateCommandList(GameEngine::Rendering::IDevice::QueueType::Graphics);
            cl->Begin();
            instance.RecordUpdate(*cl, refine, params, m_Frame++);
            cl->End();
            std::vector<GameEngine::Rendering::CommandList*> lists{cl.get()};
            m_Device->ExecuteCommandLists(lists);
            m_Device->WaitForIdle();
        }
    }

    std::unique_ptr<GameEngine::Rendering::IDevice> m_Device;
    CBTKernelSet m_KernelSet;
    uint32_t m_Frame = 0;
};

} // namespace

TEST_F(CBTDrawFacingTest, PlanarFacetsFaceUpAtEveryDepth)
{
    CBTInstance instance;
    ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
    ASSERT_TRUE(instance.InitializeRoots());
    Refine(instance, 0u, kDefaultBaseDepth + 11u, CBTIdentityFrameParams());

    const std::vector<Facet> facets = ReadDrawnFacets(instance);
    ASSERT_GT(facets.size(), 64u) << "the refinement did not produce a deep tree";
    // The identity terrain lies in the plane y = 0; a camera half a unit above or below looks straight at the facet.
    const Vector3 up(0.0f, 0.0f, 1.0f);
    const Vector3 offset(0.0f, 0.5f, 0.0f);
    uint32_t wrongAbove = 0;
    uint32_t wrongBelow = 0;
    for (const Facet& facet : facets)
    {
        const Vector3 center = Centroid(facet);
        wrongAbove += FacingFrom(facet, center + offset, center, up) != Facing::Front ? 1u : 0u;
        wrongBelow += FacingFrom(facet, center - offset, center, up) != Facing::Back ? 1u : 0u;
    }
    EXPECT_EQ(wrongAbove, 0u) << "of " << facets.size() << " facets, these are culled from above the ground";
    EXPECT_EQ(wrongBelow, 0u) << "of " << facets.size() << " facets, these draw from under the ground";
}

TEST_F(CBTDrawFacingTest, PlanetFacetsFaceOutwardOnEveryCubeFace)
{
    CBTFrameParams params{};
    WritePlanet(params, TestPlanet{kPlanetRadius, 0.0f, 0.0f, 0u});
    for (uint32_t face = 0; face < 6u; ++face)
    {
        CBTInstance instance;
        ASSERT_TRUE(instance.Initialize(*m_Device, m_KernelSet));
        ASSERT_TRUE(instance.InitializeRoots(kDomainSpherical));
        Refine(instance, face * 4u, kSphereBaseDepth + 6u, params);

        const std::vector<Facet> facets = ReadDrawnFacets(instance);
        ASSERT_GT(facets.size(), 32u) << "face " << face << ": the refinement did not produce a deep tree";
        uint32_t wrongOutside = 0;
        uint32_t wrongInside = 0;
        for (const Facet& facet : facets)
        {
            const Vector3 center = Centroid(facet);
            const Vector3 outward = center.Normalize();
            const Vector3 up = std::fabs(outward.y) > 0.9f ? Vector3(1.0f, 0.0f, 0.0f) : Vector3(0.0f, 1.0f, 0.0f);
            wrongOutside += FacingFrom(facet, center + outward * kPlanetRadius, center, up) != Facing::Front ? 1u : 0u;
            wrongInside += FacingFrom(facet, Vector3(0.0f, 0.0f, 0.0f), center, up) != Facing::Back ? 1u : 0u;
        }
        EXPECT_EQ(wrongOutside, 0u) << "face " << face << ": of " << facets.size()
                                    << " facets, these are culled from outside the planet";
        EXPECT_EQ(wrongInside, 0u) << "face " << face << ": of " << facets.size()
                                   << " facets, these draw from the planet's center";
    }
}
