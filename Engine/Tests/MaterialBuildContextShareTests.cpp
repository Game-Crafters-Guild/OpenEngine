// A compile that the material system hands to the engine's pool holds the published build
// context: the hand-off copies no path of it, and a later change of the context does not reach a
// compile that waits for a worker.

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Core/Engine.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/ParallaxReliefDepth.h"
#include "Engine/Rendering/PipelineVariantCache.h"
#include "Engine/Rendering/RenderServices.h"
#include "EngineTestShaderSetup.h"
#include "Jobs/HeldWorkers.h"
#include "MaterialCompileTestInputs.h"
#include "Memory/AllocationCountScope.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineIdentifiers.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "StagedTestPaths.h"
#include "TemporaryWorkspaceEngineFixture.h"
#include "TestDeviceHelper.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Rendering;
using GameEngine::Testing::HdrTargetFormats;
using GameEngine::Testing::StandardDocument;

namespace
{

// The materials of one count. Each hands four compiles to the pool: a draw variant, its base
// pipeline, a base-shader prewarm and a variant prewarm.
constexpr size_t kMaterials = 8;
constexpr size_t kHandOffsPerMaterial = 4;
constexpr size_t kHandOffs = kMaterials * kHandOffsPerMaterial;
// The include directories that the larger context adds. A compile reads them; a hand-off does not.
constexpr size_t kAddedIncludeDirs = 32;

// A registered material and the document it was registered from.
struct HandOffMaterial
{
    GUID Guid;
    MaterialDocument Document;
    Material* Registered = nullptr;
};

class MaterialBuildContextShareTest : public Testing::TemporaryWorkspaceEngineFixture
{
  protected:
    void SetUp() override
    {
        TemporaryWorkspaceEngineFixture::SetUp();
        if (!m_Initialized)
            return;
        // The engine installed its own shader hooks and puts the earlier ones back at its shutdown.
        // The test binary's resolver reads the shader packages from the build directory.
        Rendering::Utils::SetShaderFileLoader(nullptr);
        Rendering::Utils::SetShaderPathResolver(&Testing::EngineTestShaderPathResolver);
        m_Shaders = TestPaths::StagedRenderingShadersDir();
        if (!std::filesystem::exists(m_Shaders))
            GTEST_SKIP() << "Staged shader directory not found: " << m_Shaders.string();
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        m_Renderer = std::make_unique<RenderServices>();
        ASSERT_TRUE(m_Renderer->Initialize(m_Device.get()));
        Materials().SetMaterialBuildContext(StagedShaderContext());
    }

    // A material system that handed off a compile drains the engine's pool when it is destroyed,
    // so it goes before the engine shuts down.
    void TearDown() override
    {
        if (m_Renderer)
            m_Renderer->Shutdown();
        m_Renderer.reset();
        if (m_Device)
            m_Device->Shutdown();
        TemporaryWorkspaceEngineFixture::TearDown();
    }

    MaterialSystem& Materials() { return m_Renderer->Materials(); }
    static JobSystem::WorkStealingThreadPool& Pool() { return EngineCore::GetInstance().GetJobSystem(); }

    // The staged shaders, so a compile reads real GLSL.
    MaterialBuildContext StagedShaderContext() const
    {
        MaterialBuildContext context{};
        context.AdapterShaderDir = m_Shaders;
        context.CacheRoot = std::filesystem::temp_directory_path() / "ge_test_shader_cache";
        context.IncludeDirs = {m_Shaders};
        return context;
    }

    // Mounts `root` as the asset source `alias`, with no scan and no file watcher. The source set
    // version moves.
    static void Mount(const std::string& alias, const std::filesystem::path& root)
    {
        AssetSourceDesc source;
        source.Alias = alias;
        source.Root = root;
        source.RequiresScan = false;
        source.RegisterFileWatcher = false;
        ASSERT_TRUE(EngineCore::GetInstance().GetAssetManager().RegisterSource(source));
    }

    // Registers `document` with an async base compile, which goes to the pool, then flushes it.
    Material* RegisterAndFlush(const MaterialDocument& document)
    {
        const GUID guid = GUID::Generate();
        Material* material = Materials().RegisterMaterialFromDocument(guid, document, MaterialKeyword::None,
                                                                      MaterialSystem::BaseCompileMode::Async);
        EXPECT_NE(material, nullptr);
        EXPECT_TRUE(Materials().IsBaseCompileInFlight(guid)) << "the base compile did not go to the pool";
        Materials().FlushAsyncMaterialCompiles();
        return material;
    }

    // kMaterials materials, registered with their base pipelines published.
    std::vector<HandOffMaterial> RegisterMaterials()
    {
        std::vector<HandOffMaterial> materials(kMaterials);
        for (size_t index = 0; index < kMaterials; ++index)
        {
            HandOffMaterial& material = materials[index];
            material.Guid = GUID::Generate();
            material.Document = StandardDocument("HandOff" + std::to_string(index));
            material.Registered = Materials().RegisterMaterialFromDocument(
                material.Guid, material.Document, MaterialKeyword::None, MaterialSystem::BaseCompileMode::Async);
        }
        Materials().FlushAsyncMaterialCompiles();
        return materials;
    }

    // The requests that this thread makes while each material hands its four compiles to the held
    // pool. The compiles run and publish after the count.
    uint64_t CountHandOffRequests(const std::vector<HandOffMaterial>& materials)
    {
        MaterialSystem& system = Materials();
        PipelineVariantCache& variants = system.Variants();
        const PipelineFormatKey formats = HdrTargetFormats();
        const VertexAttributeFlags vertexFlags = VertexAttributeFlags::StandardMesh | VertexAttributeFlags::HasColor;
        const MaterialKeyword passKeywords =
            MaterialKeyword::ForwardPlus | MaterialKeyword::Instanced | MaterialKeyword::Shadows;
        uint64_t requests = 0;
        {
            Tests::HeldWorkers held(Pool());
            Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
            for (const HandOffMaterial& material : materials)
            {
                variants.WarmColorVariant(*material.Registered, vertexFlags, PrimitiveTopology::TriangleList,
                                          passKeywords, FrontFace::CounterClockwise, ColorDepthTest::Material, formats);
                variants.SubmitPendingVariantCompiles();
                system.RecompileMaterialPipeline(material.Guid, material.Document);
                system.PrewarmMaterialBaseShader(material.Document, {});
                system.PrewarmMaterialVariants(*material.Registered, passKeywords);
            }
            requests = scope.Count();
            for (const HandOffMaterial& material : materials)
                EXPECT_TRUE(system.IsBaseCompileInFlight(material.Guid)) << "a base compile did not go to the pool";
        }
        system.FlushAsyncMaterialCompiles();
        return requests;
    }

    std::filesystem::path m_Shaders;
    std::unique_ptr<IDevice> m_Device;
    std::unique_ptr<RenderServices> m_Renderer;
};

} // namespace

// The requests of a hand-off do not grow with the build context: a context with kAddedIncludeDirs
// more paths adds fewer than one request per hand-off. A copy of that context makes one request
// per added path.
TEST_F(MaterialBuildContextShareTest, AHandedOffCompileCopiesNoPathOfTheBuildContext)
{
    const std::vector<HandOffMaterial> materials = RegisterMaterials();
    for (const HandOffMaterial& material : materials)
    {
        ASSERT_NE(material.Registered, nullptr);
        ASSERT_TRUE(material.Registered->GetGraphicsPipelineId().IsValid());
    }
    const uint64_t withContext = CountHandOffRequests(materials);

    MaterialBuildContext larger = StagedShaderContext();
    for (size_t index = 0; index < kAddedIncludeDirs; ++index)
    {
        larger.IncludeDirs.push_back(m_Root / ("an-include-directory-that-no-shader-reads-" + std::to_string(index)));
        std::filesystem::create_directories(larger.IncludeDirs.back());
    }
    Materials().SetMaterialBuildContext(larger);
    const uint64_t withLargerContext = CountHandOffRequests(materials);

    RecordProperty("requests_with_context", std::to_string(withContext));
    RecordProperty("requests_with_larger_context", std::to_string(withLargerContext));
    EXPECT_LT(withLargerContext, withContext + kHandOffs)
        << kHandOffs << " hand-offs made " << withContext << " requests with the context and " << withLargerContext
        << " with " << kAddedIncludeDirs << " more include directories in it";
}

// A project switch empties the live build context while a base compile waits for a worker. The
// compile reads the context it was handed, so it still builds the material's pipeline.
TEST_F(MaterialBuildContextShareTest, AProjectSwitchDoesNotChangeTheContextOfAQueuedBaseCompile)
{
    MaterialSystem& materials = Materials();
    const GUID guid = GUID::Generate();
    Material* material = nullptr;
    {
        Tests::HeldWorkers held(Pool());
        material = materials.RegisterMaterialFromDocument(guid, StandardDocument("SwitchedWhileQueued"),
                                                          MaterialKeyword::None, MaterialSystem::BaseCompileMode::Async);
        ASSERT_NE(material, nullptr);
        ASSERT_TRUE(materials.IsBaseCompileInFlight(guid)) << "the base compile did not go to the pool";
        materials.OnProjectSwitched();
    }
    materials.FlushAsyncMaterialCompiles();

    EXPECT_TRUE(material->GetGraphicsPipelineId().IsValid())
        << "the queued base compile read the context of the switch, not the context it was handed";
}

// The material system derives its own build context from the mounts. A compile that the pool takes
// after the first derive reads that context, and a compile after a mount change reads the context
// that the change derived: here the only root of its surface is the new mount.
TEST_F(MaterialBuildContextShareTest, ACompileAfterAMountChangeReadsTheRederivedContext)
{
    // The project switch drops the injected context. The staged shaders become the editor source's
    // Shaders folder, the adapter folder of the derived context.
    Materials().OnProjectSwitched();
    ASSERT_NO_FATAL_FAILURE(Mount(std::string(kAssetSourceAliasEditor), m_Shaders.parent_path()));
    Material* firstDerive = RegisterAndFlush(StandardDocument("AfterTheFirstDerive"));
    ASSERT_NE(firstDerive, nullptr);
    EXPECT_TRUE(firstDerive->GetGraphicsPipelineId().IsValid())
        << "the compile after the first derive did not read the derived context";

    const std::filesystem::path package = m_Root / "MountedAfterTheFirstDerive";
    const std::filesystem::path surface = package / "Shaders" / "Surfaces" / "mounted_package_surface.glsl";
    std::filesystem::create_directories(surface.parent_path());
    std::filesystem::copy_file(m_Shaders / "Surfaces" / "standard_surface.glsl", surface);
    ASSERT_NO_FATAL_FAILURE(Mount("mountedpackage", package));

    MaterialDocument onThePackageSurface = StandardDocument("AfterTheMountChange");
    onThePackageSurface.surfaceShader = "Surfaces/mounted_package_surface.glsl";
    Material* afterTheChange = RegisterAndFlush(onThePackageSurface);
    ASSERT_NE(afterTheChange, nullptr);
    EXPECT_TRUE(afterTheChange->GetGraphicsPipelineId().IsValid())
        << "the compile after the mount change read the context from before the change";
}
