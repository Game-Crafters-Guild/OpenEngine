// An open world names a model or a material whose file is not there or cannot be read. When the file comes, the
// entities that missed it bind in the same world: a person copies the file, repairs it, or pulls it.

#include "HeldAssetImportFixture.h"

#include "AssetDatabase/AssetStore_TextJsonl.h"
#include "Assets/ExpectedAssetWrite.h"
#include "Components/Name.h"
#include "Components/Rendering/MeshRenderer.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/SceneResolveService.h"

#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;

namespace
{

class SceneResolveReturnedAssetTest : public Testing::HeldAssetImportFixture
{
  protected:
    void SetUp() override
    {
        HeldAssetImportFixture::SetUp();
        if (!m_ServicesInitialized)
            return;
        m_Gate.Release();
        Assets().SetHotReloadEnabled(true);
        m_World = EnableRenderingLoop();
        ASSERT_NE(m_World, nullptr);
    }

    static AssetManager& Assets() { return EngineCore::GetInstance().GetAssetManager(); }

    static SceneResolveService& EngineResolves()
    {
        return EngineCore::GetInstance().GetRenderingLoop()->GetSceneResolveService();
    }

    static GUID GuidOfPath(const std::string& relative)
    {
        return AssetRegistry::DeriveGuidForSourcePath(kAssetSourceAliasProject, relative);
    }

    // Writes the asset file and reports it, as the file watcher does for a file that another program wrote.
    void WriteAndReport(const std::string& relative, const char* contents) const
    {
        const std::filesystem::path file = m_Root / "Assets" / relative;
        std::filesystem::create_directories(file.parent_path());
        ExpectedAssetWrite write = Assets().ExpectWrite(file);
        std::ofstream(file, std::ios::binary | std::ios::trunc) << contents;
        write.Report(file);
    }

    static ECS::EntityHandle Spawn(ECS::World& world, const GUID& modelGuid, const GUID& materialGuid = GUID::Null())
    {
        Components::MeshRenderer meshRenderer{};
        meshRenderer.modelAssetGuid.Set(modelGuid);
        if (!materialGuid.IsNull())
            meshRenderer.materialAssetGuid.Set(materialGuid);
        return world.Create<Components::MeshRenderer>(meshRenderer).GetHandle();
    }

    static bool IsBound(const ECS::World& world, ECS::EntityHandle entity)
    {
        return world.GetComponent<Components::MeshRenderer>(entity)->meshGpuHandleId != 0;
    }

    bool IsRegistered(const GUID& materialGuid)
    {
        return m_Services->Materials().Registry().Find(materialGuid) != nullptr;
    }

    ECS::World* m_World = nullptr;
};

} // namespace

TEST_F(SceneResolveReturnedAssetTest, AModelAndAMaterialWhoseFilesComeAreDrawnInTheOpenWorld)
{
    const GUID model = GuidOfPath("crate.gltf");
    const GUID material = GuidOfPath("brick.material");
    const ECS::EntityHandle crate = Spawn(*m_World, model, material);
    ASSERT_TRUE(StepFramesUntil([] {
        const SceneResolveCounts counts = EngineResolves().Counts();
        return counts.MissedEntities == 1 && counts.MissedMaterials == 1;
    }));

    WriteAndReport("crate.gltf", Testing::kHeldTriangleGltf);
    WriteAndReport("brick.material", Testing::kHeldMinimalMaterial);

    EXPECT_TRUE(StepFramesUntil([&] { return IsBound(*m_World, crate); })) << "the entity has no mesh";
    EXPECT_TRUE(StepFramesUntil([&] { return IsRegistered(material); })) << "the material is not registered";
}

TEST_F(SceneResolveReturnedAssetTest, AFileThatCouldNotBeReadIsDrawnAfterItsRepair)
{
    WriteAndReport("crate.gltf", "{");
    WriteAndReport("brick.material", "{");
    const ECS::EntityHandle crate = Spawn(*m_World, GuidOfPath("crate.gltf"), GuidOfPath("brick.material"));
    ASSERT_TRUE(StepFramesUntil([] {
        const SceneResolveCounts counts = EngineResolves().Counts();
        return counts.MissedEntities == 1 && counts.MissedMaterials == 1;
    }));

    WriteAndReport("crate.gltf", Testing::kHeldTriangleGltf);
    WriteAndReport("brick.material", Testing::kHeldMinimalMaterial);

    EXPECT_TRUE(StepFramesUntil([&] { return IsBound(*m_World, crate); })) << "the entity has no mesh";
    EXPECT_TRUE(StepFramesUntil([&] { return IsRegistered(GuidOfPath("brick.material")); }))
        << "the material is not registered";
}

// A pull brings the row of the asset table and the file. The asset moved before the commit, so its GUID is the one of
// its first path, and the GUID of its path now is a second name of it.
TEST_F(SceneResolveReturnedAssetTest, AModelThatAPullBringsIsDrawnUnderEachOfItsGuids)
{
    const GUID model = GuidOfPath("crate.gltf");
    const GUID modelOfPath = GuidOfPath("Props/crate.gltf");
    // The loop asks again for each entity of a chunk that a bind writes, so the entities are in two chunks.
    Components::MeshRenderer namesPath{};
    namesPath.modelAssetGuid.Set(modelOfPath);
    const std::array entities = {
        Spawn(*m_World, model),
        m_World->Create<Components::MeshRenderer, Components::Name>(namesPath, Components::Name{"Crate"}).GetHandle()};
    ASSERT_TRUE(StepFramesUntil([] { return EngineResolves().Counts().MissedEntities == 2; }));

    AssetDatabase::AssetStore_TextJsonl table(nullptr);
    AssetDatabase::AssetRecord row;
    row.guid = model;
    row.path = "Props/crate.gltf";
    row.type = AssetType::Model;
    ASSERT_TRUE(table.UpsertAsset(row, nullptr));
    ASSERT_TRUE(table.AddRedirect(model, modelOfPath, nullptr));
    ASSERT_TRUE(table.SaveToFile(m_Root / kDefaultAssetDatabaseFile, nullptr));
    WriteAndReport("Props/crate.gltf", Testing::kHeldTriangleGltf);

    ASSERT_EQ(Registry().ResolveRecordGuid(modelOfPath), model) << "the pull gave the file another GUID";
    for (const ECS::EntityHandle entity : entities)
        EXPECT_TRUE(StepFramesUntil([&] { return IsBound(*m_World, entity); })) << "the entity has no mesh";
}

// One step can end between two entities of a missed model. A file that comes then waits until both have missed it.
TEST_F(SceneResolveReturnedAssetTest, AFileThatComesBetweenTwoMissesBindsBothEntities)
{
    ECS::World world;
    const GUID model = GuidOfPath("crate.gltf");
    const std::array entities = {Spawn(world, model), Spawn(world, model)};
    SceneResolveService resolves;
    (void)resolves.EnqueueWorld(world, &*m_Services);
    const auto takeOne = [&] { (void)resolves.Step(world, &*m_Services, std::chrono::microseconds(0)); };
    ASSERT_TRUE(Tests::HoldsBeforeHangGuard([&] {
        takeOne();
        return resolves.Counts().MissedEntities == 1;
    }));
    ASSERT_EQ(resolves.Counts().HeldEntities, 1u);

    ASSERT_EQ(RegisterFile("crate.gltf", Testing::kHeldTriangleGltf), model);
    resolves.NoteChangedFiles(std::array{model});

    for (const ECS::EntityHandle entity : entities)
        EXPECT_TRUE(Tests::HoldsBeforeHangGuard([&] {
            takeOne();
            return IsBound(world, entity);
        })) << "the entity has no mesh";
}
