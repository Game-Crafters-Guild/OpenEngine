// The recorded box of each mesh of a model: what the record holds, how a renderer finds its mesh in it, and the box
// that a ray tests an entity by while its model still loads.

#include "HeldAssetImportFixture.h"

#include "AssetCore/AssetEvents.h"
#include "AssetDatabase/AssetDbCache_Sqlite.h"
#include "Assets/RecordedMeshBounds.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "Engine/Rendering/SceneResolveService.h"
#include "Scene/SceneRaycast.h"
#include "Scene/SceneTlas.h"

#include <array>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace GameEngine::Engine::Renderer
{
namespace
{
using Mathematics::BoundingBox;
using Mathematics::Vector3;

// The box of kHeldTriangleGltf, whose corners in the file are (0, 0, 0), (1, 0, 0) and (0, 1, 0). The import mirrors X.
const BoundingBox kTriangleBox{{-0.5f, 0.5f, 0.0f}, {0.5f, 0.5f, 0.0f}};
// The box of an older version of the file, 40 m wide.
const BoundingBox kOlderBox{{0.0f, 5.0f, 0.0f}, {20.0f, 5.0f, 20.0f}};

testing::AssertionResult SameBox(const BoundingBox& actual, const BoundingBox& expected)
{
    const auto print = [](const BoundingBox& box) { return testing::PrintToString(std::array{box.center.x, box.center.y,
        box.center.z, box.halfExtents.x, box.halfExtents.y, box.halfExtents.z}); };
    if (print(actual) == print(expected))
        return testing::AssertionSuccess();
    return testing::AssertionFailure() << print(actual) << " is not " << print(expected);
}

Components::MeshRenderer ShowsMesh(uint32 meshId, std::string_view name = {})
{
    Components::MeshRenderer renderer{};
    renderer.meshId = meshId;
    renderer.MeshNameId = name.empty() ? 0 : Components::HashMeshName(name);
    return renderer;
}

const std::vector<RecordedMeshBounds> kKit = {{Components::HashMeshName("Wall"), kOlderBox},
                                              {Components::HashMeshName("Handle"), kTriangleBox},
                                              {Components::HashMeshName("Marker"), {{}, {}}}};
} // namespace

TEST(RecordedMeshBounds, TheTextHoldsEachBoxAndADamagedTextHoldsNone)
{
    const std::string text = EncodeMeshBounds(kKit);
    const std::vector<RecordedMeshBounds> read = DecodeMeshBounds(text);
    ASSERT_EQ(read.size(), kKit.size());
    for (std::size_t mesh = 0; mesh < read.size(); ++mesh)
    {
        EXPECT_EQ(read[mesh].NameHash, kKit[mesh].NameHash);
        EXPECT_TRUE(SameBox(read[mesh].Box, kKit[mesh].Box));
    }
    EXPECT_TRUE(DecodeMeshBounds({}).empty());
    EXPECT_TRUE(DecodeMeshBounds(std::string_view(text).substr(0, text.size() - 8)).empty());
    EXPECT_TRUE(DecodeMeshBounds("not base64!").empty());
}

TEST(RecordedMeshBounds, ARendererFindsTheBoxOfTheOneMeshItShows)
{
    ASSERT_NE(FindMeshBounds(kKit, ShowsMesh(1)), nullptr);
    EXPECT_TRUE(SameBox(*FindMeshBounds(kKit, ShowsMesh(1)), kTriangleBox));
    ASSERT_NE(FindMeshBounds(kKit, ShowsMesh(0, "handle")), nullptr);
    EXPECT_TRUE(SameBox(*FindMeshBounds(kKit, ShowsMesh(0, "handle")), kTriangleBox));
    // As the bind does: the first mesh for no choice, and for an index past the end.
    ASSERT_NE(FindMeshBounds(kKit, ShowsMesh(0)), nullptr);
    EXPECT_TRUE(SameBox(*FindMeshBounds(kKit, ShowsMesh(0)), kOlderBox));
    ASSERT_NE(FindMeshBounds(kKit, ShowsMesh(9)), nullptr);
    EXPECT_TRUE(SameBox(*FindMeshBounds(kKit, ShowsMesh(9)), kOlderBox));
    // No size, no such name, no record.
    EXPECT_EQ(FindMeshBounds(kKit, ShowsMesh(2)), nullptr);
    EXPECT_EQ(FindMeshBounds(kKit, ShowsMesh(0, "Window")), nullptr);
    EXPECT_EQ(FindMeshBounds({}, ShowsMesh(0)), nullptr);
}

namespace
{
class RecordedMeshBoundsTest : public Testing::HeldAssetImportFixture
{
  protected:
    void SetUp() override
    {
        AssetRegistry::SetAssetDbCacheFactory([] { return std::make_unique<AssetDatabase::AssetDbCache_Sqlite>(); });
        HeldAssetImportFixture::SetUp();
    }

    void TearDown() override
    {
        HeldAssetImportFixture::TearDown();
        AssetRegistry::SetAssetDbCacheFactory({});
    }

    // The registry opens the derived cache of a project that has an asset database file.
    void WriteWorkspaceFiles() override
    {
        std::ofstream(m_Root / kDefaultAssetDatabaseFile) << "{\"format\":\"assetdb\",\"version\":2}\n";
    }

    static void RecordOlderBox(const GUID& model)
    {
        const RecordedMeshBounds older{Components::HashMeshName("Tri"), kOlderBox};
        ASSERT_TRUE(Registry().SetDerivedValue(model, kMeshBoundsDerivedKey, EncodeMeshBounds({&older, 1})))
            << "the project has no derived cache";
    }

    static ECS::EntityHandle Spawn(ECS::World& world, const GUID& model)
    {
        Components::MeshRenderer renderer{};
        renderer.modelAssetGuid.Set(model);
        const ECS::EntityHandle entity = world.Create<Components::MeshRenderer>(renderer).GetHandle();
        world.AddComponentImmediate(entity, Components::WorldTransform{});
        return entity;
    }

    static bool IsBound(const ECS::World& world, ECS::EntityHandle entity)
    {
        return world.GetComponent<Components::MeshRenderer>(entity)->meshGpuHandleId != 0;
    }

    static const Components::LocalBounds* BoundsOf(const ECS::World& world, ECS::EntityHandle entity)
    {
        return world.GetComponent<Components::LocalBounds>(entity);
    }

    static std::size_t RecordedBoxes(ECS::World& world)
    {
        return Scene::GetSceneTlas(world).GetRecordedBoundsForTesting().Boxes;
    }

    // The hit of an editor click straight down from `height`, 15 m beside the origin: outside a 1 m box, and inside
    // kOlderBox, which is 10 m high. A valid `only` restricts the ray to that entity.
    static Scene::PickHit ClickBesideTheOrigin(ECS::World& world, float64 height = 50.0, ECS::EntityHandle only = {})
    {
        Scene::PickOptions options;
        options.IncludeBoundsFallback = true;
        options.RestrictToEntity = only;
        const Mathematics::WorldRay click{Mathematics::WorldPosition{15.0, height, 0.0}, Vector3{0.0f, -1.0f, 0.0f}};
        return Scene::RaycastScene(click, world, options).Best;
    }
};
} // namespace

// A click on a building that still loads finds it by its recorded size. LocalBounds means that the model is bound, so
// the entity has none until then. The bind ends the recorded box, also one that is older than the file.
TEST_F(RecordedMeshBoundsTest, AClickFindsAnEntityByItsRecordedBoxUntilItsModelBinds)
{
    const GUID model = RegisterHeldModel(/*fails=*/false);
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    RecordOlderBox(model);

    const ECS::EntityHandle building = Spawn(*world, model);
    ASSERT_TRUE(StepFramesUntil([&] { return RecordedBoxes(*world) == 1; }));
    ASSERT_FALSE(m_Gate.IsReleased()) << "the frames waited for the model";
    EXPECT_EQ(BoundsOf(*world, building), nullptr) << "a reader of LocalBounds takes the entity for bound";
    for (const ECS::EntityHandle only : {ECS::EntityHandle{}, building})
    {
        const Scene::PickHit click = ClickBesideTheOrigin(*world, 50.0, only);
        EXPECT_EQ(click.Entity, building);
        EXPECT_TRUE(click.MeshBvhPending) << "a drop is placed on a box that can be of an older file";
    }

    m_Gate.Release();
    ASSERT_TRUE(StepFramesUntil([&] { return IsBound(*world, building); }));
    ASSERT_NE(BoundsOf(*world, building), nullptr);
    EXPECT_TRUE(SameBox(BoundsOf(*world, building)->Box, kTriangleBox));
    EXPECT_EQ(RecordedBoxes(*world), 0u);
    EXPECT_EQ(ClickBesideTheOrigin(*world).Entity, ECS::EntityHandle{}) << "the recorded box outlived the bind";
}

// The camera is in a hall that still loads: a click finds the chair in the hall, and not the hall around the camera.
TEST_F(RecordedMeshBoundsTest, AClickFromInsideARecordedBoxFindsWhatIsInTheBox)
{
    const GUID model = RegisterHeldModel(/*fails=*/false);
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    RecordOlderBox(model);
    const ECS::EntityHandle hall = Spawn(*world, model);
    const ECS::EntityHandle chair = world->Create<Components::MeshRenderer>({}).GetHandle();
    Components::WorldTransform place{};
    place.Position = Mathematics::WorldPosition{15.0, 1.0, 0.0};
    world->AddComponentImmediate(chair, place);
    world->AddComponentImmediate(chair, Components::LocalBounds{});
    ASSERT_TRUE(StepFramesUntil([&] { return RecordedBoxes(*world) == 1; }));

    constexpr float64 kInsideTheHall = 5.0;
    const Scene::PickHit click = ClickBesideTheOrigin(*world, kInsideTheHall);
    EXPECT_EQ(click.Entity, chair);
    EXPECT_FALSE(click.MeshBvhPending) << "the chair has the box of its own mesh";
    EXPECT_EQ(ClickBesideTheOrigin(*world, kInsideTheHall, hall).Entity, ECS::EntityHandle{});
    ASSERT_FALSE(m_Gate.IsReleased()) << "the hall was bound";
}

// The bind records the boxes for the next session, in the cache only: a value in the project's database would show as
// a change in version control for each model that somebody opens.
TEST_F(RecordedMeshBoundsTest, ABoundModelRecordsItsBoxesInTheCacheAndNotInTheProjectDatabase)
{
    const GUID model = RegisterHeldModel(/*fails=*/false);
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    RecordOlderBox(model);
    Spawn(*world, model);
    m_Gate.Release();

    std::vector<RecordedMeshBounds> recorded;
    EXPECT_TRUE(StepFramesUntil([&] {
        std::string text;
        if (Registry().TryGetDerivedValue(model, kMeshBoundsDerivedKey, text))
            recorded = DecodeMeshBounds(text);
        return !recorded.empty() && SameBox(recorded.front().Box, kTriangleBox);
    })) << "the bind did not replace the older record";
    ASSERT_EQ(recorded.size(), 1u);
    EXPECT_EQ(recorded.front().NameHash, Components::HashMeshName("Tri"));

    AssetMetadata metadata;
    ASSERT_TRUE(Registry().TryGetAssetMetadata(model, metadata));
    std::string stored;
    EXPECT_FALSE(Registry().TryGetMetaValue(metadata.Path, kMeshBoundsDerivedKey, stored)) << stored;
}

// A model that does not load draws nothing, so no box of an older file is left.
TEST_F(RecordedMeshBoundsTest, AModelThatDoesNotLoadLeavesNoRecordedBox)
{
    const GUID model = RegisterHeldModel(/*fails=*/true);
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    RecordOlderBox(model);
    const ECS::EntityHandle entity = Spawn(*world, model);
    ASSERT_TRUE(StepFramesUntil([&] { return RecordedBoxes(*world) == 1; }));

    m_Gate.Release();
    EXPECT_TRUE(StepFramesUntil([&] { return RecordedBoxes(*world) == 0; }));
    EXPECT_FALSE(IsBound(*world, entity));
}

// An entity that shows another model while it waits: the size of the first model is not the size of the second, which
// has no record here.
TEST_F(RecordedMeshBoundsTest, AnEntityThatChangesItsModelLeavesTheBoxOfTheFirst)
{
    const GUID first = RegisterHeldModel(/*fails=*/false);
    const GUID second = RegisterHeldModel(/*fails=*/false, /*skinned=*/false, "second_triangle.gltf");
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    RecordOlderBox(first);
    const ECS::EntityHandle entity = Spawn(*world, first);
    ASSERT_TRUE(StepFramesUntil([&] { return RecordedBoxes(*world) == 1; }));

    world->GetComponentForWrite<Components::MeshRenderer>(entity)->modelAssetGuid.Set(second);
    EXPECT_TRUE(StepFramesUntil([&] { return RecordedBoxes(*world) == 0; }));
    EXPECT_FALSE(m_Gate.IsReleased()) << "the box went with the bind and not with the change";
}

// An entity that shows no model any more is held until the model lands, but a click does not find it by that model.
TEST_F(RecordedMeshBoundsTest, AnEntityWhoseModelIsTakenAwayWhileItWaitsLeavesNoRecordedBox)
{
    const GUID model = RegisterHeldModel(/*fails=*/false);
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    RecordOlderBox(model);
    const ECS::EntityHandle entity = Spawn(*world, model);
    ASSERT_TRUE(StepFramesUntil([&] { return RecordedBoxes(*world) == 1; }));

    world->GetComponentForWrite<Components::MeshRenderer>(entity)->modelAssetGuid.Set(GUID{});
    EXPECT_TRUE(StepFramesUntil([&] { return RecordedBoxes(*world) == 0; }));
    EXPECT_FALSE(m_Gate.IsReleased()) << "the box went when the model landed and not with the change";
}

// The asset manager lets the model go while its entity waits: the record is of a file that can be another one now.
TEST_F(RecordedMeshBoundsTest, AModelThatIsDroppedWhileItsEntityWaitsLeavesNoRecordedBox)
{
    const GUID model = RegisterHeldModel(/*fails=*/false);
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    RecordOlderBox(model);
    const ECS::EntityHandle entity = Spawn(*world, model);
    ASSERT_TRUE(StepFramesUntil([&] { return RecordedBoxes(*world) == 1; }));

    AssetMetadata metadata;
    ASSERT_TRUE(Registry().TryGetAssetMetadata(model, metadata));
    EngineCore::GetInstance().GetAssetManager().GetEventDispatcher().DispatchEvent(
        AssetEvents::AssetUnloaded(model, AssetType::Model, metadata.Path));
    EXPECT_TRUE(StepFramesUntil([&] { return RecordedBoxes(*world) == 0; }));
    EXPECT_FALSE(m_Gate.IsReleased()) << "the box went with the bind and not with the drop";

    m_Gate.Release();
    EXPECT_TRUE(StepFramesUntil([&] { return IsBound(*world, entity); })) << "the entity waits for ever";
}

TEST_F(RecordedMeshBoundsTest, AnEntityDestroyedWhileItWaitsLeavesNoRecordedBox)
{
    const GUID model = RegisterHeldModel(/*fails=*/false);
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    RecordOlderBox(model);
    const ECS::EntityHandle entity = Spawn(*world, model);
    ASSERT_TRUE(StepFramesUntil([&] { return RecordedBoxes(*world) == 1; }));

    world->DestroyEntity(entity);
    EXPECT_TRUE(StepFramesUntil([&] { return RecordedBoxes(*world) == 0; }));
    EXPECT_FALSE(m_Gate.IsReleased());
}

} // namespace GameEngine::Engine::Renderer
