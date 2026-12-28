#include <gtest/gtest.h>

#include "Components/SceneEntityTag.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Spline/SplineExtrude.h"
#include "Components/Spline/SplineNetworkMember.h"
#include "Components/Spline/SplineNetworkOverrides.h"
#include "Components/Spline/SplinePaving.h"
#include "Components/Spline/SplineWall.h"
#include "Components/Transform.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Reflection.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "Scene/ReflectionSceneSchema.h"
#include "Scene/SceneDoc.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"
#include "SplineECS/SplineService.h"
#include "SplineECS/Systems/SplineExtractionSystem.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;

namespace
{
using Handle = SplineECS::SplineHandle;

// A saved spline must reload as its own service spline. The Spline schema writes the control
// points and binds a fresh handle on load; the SplineComponent's handle words are runtime-only,
// so no schema may write them into a file and no file may write them into a component.
class SplineSceneSerialization : public testing::Test
{
  protected:
    bool ownsService = false;
    std::filesystem::path directory;
    std::vector<Handle> allocated;

    void SetUp() override
    {
        Scene::EnsureBuiltInSchemasRegistered();
        ASSERT_NE(ECS::ComponentFieldRegistry::FindByName("SplineComponent"), 0u);
        ownsService = !SplineECS::SplineService::IsInitialized();
        if (ownsService)
            SplineECS::SplineService::Initialize();
        directory = std::filesystem::temp_directory_path() /
            ("GameEngine_SplineScene_" + std::to_string(
                std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(directory);
    }

    void TearDown() override
    {
        if (auto* service = SplineECS::SplineService::TryGet())
            for (const auto handle : allocated)
                if (service->IsValid(handle))
                    service->DestroySpline(handle);
        if (ownsService)
            SplineECS::SplineService::Shutdown();
        std::error_code ignored;
        if (!directory.empty())
            std::filesystem::remove_all(directory, ignored);
    }

    Handle Create(float offset = 0)
    {
        auto& service = SplineECS::SplineService::Get();
        const auto handle = service.CreateSpline(Spline::SplineType::Linear, false);
        allocated.push_back(handle);
        auto* data = service.GetSplineData(handle);
        data->AddPoint({offset - 4, 2, -8}, .25f);
        data->AddPoint({offset + 7, 5, 3}, .75f);
        data->Points[0].Rotation = {10, 20, 30};
        data->Points[0].Scale = {1, 2, 3};
        data->Points[0].Roll = .5f;
        data->Points[0].TangentIn = {-1, 2, 3};
        data->Points[0].TangentOut = {4, 5, -6};
        service.RebuildCache(handle);
        return handle;
    }

    ECS::EntityHandle Attach(ECS::World& world, Handle handle)
    {
        const Components::SceneEntityTag tag = Components::MakeSceneEntityTag("curve");
        Components::SplineComponent component;
        component.SplineDataIndex = handle.Index();
        component.SplineDataGeneration = handle.Generation();
        component.DefaultRadius = 2.5f;
        return world.Create(tag, Components::Transform{}, component).GetHandle();
    }

    ECS::EntityHandle Find(ECS::World& world, std::string_view id = "curve")
    {
        ECS::EntityHandle result{};
        world.Query<ECS::Read<Components::SceneEntityTag>>().Each(
            [&](ECS::EntityHandle entity, const Components::SceneEntityTag& tag)
            { if (tag.View() == id) result = entity; });
        return result;
    }

    Handle Stored(ECS::World& world, ECS::EntityHandle entity)
    {
        const auto* component = world.GetComponent<Components::SplineComponent>(entity);
        if (!component)
            return {};
        const Handle handle{component->SplineDataIndex, component->SplineDataGeneration};
        allocated.push_back(handle);
        return handle;
    }

    std::string Portable(const ECS::World& world, ECS::EntityHandle entity)
    {
        std::vector<std::string> lines;
        Scene::SceneSchemaRegistry::Find("Spline")->Serialize(world, entity, Scene::SceneWriteContext::WithoutWorld(), lines);
        std::string result;
        for (const auto& line : lines)
            result += line + '\n';
        return result;
    }

    // The block a build without the type claim wrote beside the Spline block: the reflected
    // component name with the live service handle and the two settings the Spline block also
    // carries (here deliberately different, so a test can tell which block won).
    static std::string StaleReflectedBlock(Handle handle)
    {
        return "SplineComponent.SplineDataIndex = " + std::to_string(handle.Index()) +
            "\nSplineComponent.SplineDataGeneration = " + std::to_string(handle.Generation()) +
            "\nSplineComponent.DefaultRadius = 99\nSplineComponent.Enabled = false\n";
    }

    static bool WriteText(const std::filesystem::path& path, const std::string& text)
    {
        std::ofstream file(path);
        file << text;
        file.close();
        return file.good();
    }

    bool Write(const std::filesystem::path& path, const std::string& body)
    {
        return WriteText(path, "[scene name=\"Spline serialization\" version=1]\n[entity id=\"curve\"]\n" + body);
    }

    static std::string Read(const std::filesystem::path& path)
    {
        std::ifstream file(path);
        return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    }

    bool Load(ECS::World& world, const std::filesystem::path& path)
    {
        Scene::SceneReadOptions options;
        const Scene::SceneInstantiateResult loaded = Scene::ReadSceneInto(world, path, options);
        const Scene::SceneDegradation& degradation = loaded.Degradation;
        EXPECT_TRUE(loaded) << loaded.Error->message;
        EXPECT_FALSE(degradation.IsDegraded());
        SplineECS::SplineExtractionSystem{}.Update(world, 0);
        return loaded && !degradation.IsDegraded();
    }

    // A spline block of two points, then one more point line that names the point `index`.
    static std::string TwoPointsAndAPointLine(std::string_view index)
    {
        return "Spline.type = 2\nSpline.closed = false\nSpline.pointCount = 2\n"
               "Spline.point0.position = (1, 2, 3)\nSpline.point1.position = (4, 5, 6)\n"
               "Spline.point" + std::string(index) + ".position = (7, 8, 9)\n";
    }

    // The service spline of the "curve" entity, or null when the load gave it none.
    const Spline::SplineData* LoadedSpline(ECS::World& world)
    {
        const auto entity = Find(world);
        if (!entity.IsValid())
            return nullptr;
        return SplineECS::SplineService::Get().GetSplineData(Stored(world, entity));
    }

    static void ExpectPosition(const Spline::SplineData& data, size_t index, float x, float y, float z)
    {
        ASSERT_LT(index, data.Points.size());
        const Mathematics::Vector3& position = data.Points[index].Position;
        EXPECT_EQ(position.x, x) << "point " << index;
        EXPECT_EQ(position.y, y) << "point " << index;
        EXPECT_EQ(position.z, z) << "point " << index;
    }

    // Applies the spline line `key = value` with no file to a spline entity of two points: the schema
    // refuses it with `range` in its message, and both points stay as they were.
    void ExpectTheSchemaRefuses(std::string_view key, std::string_view value, std::string_view range)
    {
        ECS::World world;
        const Handle handle = Create();
        const auto entity = Attach(world, handle);
        std::string error;
        EXPECT_FALSE(Scene::SceneSchemaRegistry::Find("Spline")->ApplyProperty(world, entity, {}, key, value, &error));
        EXPECT_NE(error.find(range), std::string::npos) << error;
        const Spline::SplineData* data = SplineECS::SplineService::Get().GetSplineData(handle);
        ASSERT_NE(data, nullptr);
        EXPECT_EQ(data->Points.size(), 2u);
        ExpectPosition(*data, 0, -4, 2, -8);
        ExpectPosition(*data, 1, 7, 5, 3);
    }

    // Reads the scene at `path` into a world that holds a spline entity of two points. The read fails at
    // `line` of `file` with the fix, and the world keeps its entity and both points.
    void ExpectTheReadStopsAt(const std::filesystem::path& path, const std::filesystem::path& file, int line)
    {
        ECS::World world;
        Attach(world, Create());
        const std::size_t entities = world.GetEntityCount();

        Scene::SceneReadOptions options;
        const Scene::SceneInstantiateResult result = Scene::ReadSceneInto(world, path, options);
        ASSERT_FALSE(result);
        EXPECT_EQ(result.Error->file.filename(), file.filename());
        EXPECT_EQ(result.Error->line, line);
        EXPECT_NE(result.Error->message.find("Split the curve into two or more spline entities"), std::string::npos)
            << result.Error->message;
        EXPECT_FALSE(result.Error->worldCleared);

        EXPECT_EQ(world.GetEntityCount(), entities);
        const Spline::SplineData* data = LoadedSpline(world);
        ASSERT_NE(data, nullptr);
        EXPECT_EQ(data->Points.size(), 2u);
        ExpectPosition(*data, 0, -4, 2, -8);
        ExpectPosition(*data, 1, 7, 5, 3);
    }
};

TEST_F(SplineSceneSerialization, SaveIsPortableAndReloadOwnsIndependentGeometry)
{
    ECS::World original;
    const auto originalHandle = Create();
    const auto originalEntity = Attach(original, originalHandle);
    const auto expected = Portable(original, originalEntity);
    const auto path = directory / "saved.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(original, path));
    const auto saved = Read(path);
    EXPECT_EQ(saved.find("SplineComponent."), std::string::npos) << saved;
    EXPECT_NE(saved.find("Spline.point1.position"), std::string::npos);
    EXPECT_EQ(Scene::SceneSchemaRegistry::ReflectionSchemaForUnhandledType(
        ECS::ComponentFieldRegistry::FindByName("SplineComponent")), nullptr);

    std::vector<Handle> protectedHandles{originalHandle};
    for (int i = 0; i < 7; ++i)
        protectedHandles.push_back(Create(100.f + i));
    ECS::World loaded;
    SplineECS::SplineService::RegisterWorldHooks(loaded);
    ASSERT_TRUE(Load(loaded, path));
    const auto entity = Find(loaded);
    ASSERT_TRUE(entity.IsValid());
    const auto loadedHandle = Stored(loaded, entity);
    auto& service = SplineECS::SplineService::Get();
    ASSERT_TRUE(service.IsValid(loadedHandle));
    for (const auto handle : protectedHandles)
        ASSERT_FALSE(loadedHandle == handle) << "Reload acquired a live spline's service handle";
    EXPECT_EQ(Portable(loaded, entity), expected);

    std::vector<float> before;
    for (const auto handle : protectedHandles)
        before.push_back(service.GetSplineData(handle)->Points[0].Position.x);
    std::string error;
    ASSERT_TRUE(Scene::SceneSchemaRegistry::Find("Spline")->ApplyProperty(
        loaded, entity, {}, "point0.position", "(300, 4, 500)", &error)) << error;
    SplineECS::SplineExtractionSystem{}.Update(loaded, 0);
    EXPECT_FLOAT_EQ(service.GetSplineData(loadedHandle)->Points[0].Position.x, 300);
    for (size_t i = 0; i < protectedHandles.size(); ++i)
        EXPECT_FLOAT_EQ(service.GetSplineData(protectedHandles[i])->Points[0].Position.x, before[i]);
    ASSERT_TRUE(Scene::SceneSchemaRegistry::Find("Spline")->Remove(loaded, entity));
    EXPECT_FALSE(service.IsValid(loadedHandle));
    EXPECT_EQ(Portable(original, originalEntity), expected);
    for (const auto handle : protectedHandles)
        EXPECT_TRUE(service.IsValid(handle));
}

// A load closes the scene that the world has, and the points of that scene go with it.
TEST_F(SplineSceneSerialization, TenLoadsOfASceneKeepThePointsOfOne)
{
    const std::filesystem::path path = directory / "Reload.scene";
    ASSERT_TRUE(Write(path, "Spline.type = 2\nSpline.pointCount = 2\nSpline.point1.position = (4, 5, 6)\n"));
    ECS::World world;
    SplineECS::SplineService::RegisterWorldHooks(world);
    const uint32 before = SplineECS::SplineService::Get().GetActiveSplineCount();
    for (int i = 0; i < 10; ++i)
        ASSERT_TRUE(Load(world, path));
    EXPECT_EQ(SplineECS::SplineService::Get().GetActiveSplineCount(), before + 1);
    const Spline::SplineData* data = LoadedSpline(world);
    ASSERT_NE(data, nullptr);
    ExpectPosition(*data, 1, 4, 5, 6);
}

// A wall's corner is derived from its spline's type whenever the component is
// added, a scene load included; the saved value is applied over it, so a Round
// wall on a spline of straight segments, which would be derived Miter, loads
// Round.
TEST_F(SplineSceneSerialization, AWallsSavedCornerWinsOverTheOneItsSplineWouldGive)
{
    ECS::World original;
    const auto entity = Attach(original, Create());
    Components::SplineWall wall{};
    wall.Corner = Components::SplineWallCorner::Round;
    original.AddComponentImmediate(entity, wall);
    const auto path = directory / "wall.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(original, path));

    ECS::World loaded;
    ASSERT_TRUE(Load(loaded, path));
    const auto reloaded = Find(loaded);
    ASSERT_TRUE(reloaded.IsValid());
    Stored(loaded, reloaded);
    const auto* loadedWall = loaded.GetComponent<Components::SplineWall>(reloaded);
    ASSERT_NE(loadedWall, nullptr);
    EXPECT_EQ(loadedWall->Corner, Components::SplineWallCorner::Round);
}

// The derivation runs at load too, before the saved fields: a wall on a curved
// spline whose file carries no Corner line loads Round, the corner its spline
// gives, not the component's static Miter. With the saved value applied after
// it (the test above), the order is pinned from both sides.
TEST_F(SplineSceneSerialization, AWallSavedWithoutACornerTakesTheOneItsSplineGives)
{
    auto& service = SplineECS::SplineService::Get();
    const auto handle = service.CreateSpline(Spline::SplineType::CatmullRom, false);
    allocated.push_back(handle);
    auto* data = service.GetSplineData(handle);
    data->AddPoint({0, 0, 0}, 1.0f);
    data->AddPoint({4, 0, 3}, 1.0f);
    data->AddPoint({8, 0, 0}, 1.0f);
    service.RebuildCache(handle);

    ECS::World original;
    const auto entity = Attach(original, handle);
    original.AddComponentImmediate(entity, Components::SplineWall{});
    const auto path = directory / "wall-no-corner.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(original, path));
    std::string text = Read(path);
    const size_t line = text.find("SplineWall.Corner = ");
    ASSERT_NE(line, std::string::npos) << text;
    text.erase(line, text.find('\n', line) + 1u - line);
    {
        std::ofstream file(path, std::ios::trunc);
        file << text;
    }

    ECS::World loaded;
    ASSERT_TRUE(Load(loaded, path));
    const auto reloaded = Find(loaded);
    ASSERT_TRUE(reloaded.IsValid());
    Stored(loaded, reloaded);
    const auto* loadedWall = loaded.GetComponent<Components::SplineWall>(reloaded);
    ASSERT_NE(loadedWall, nullptr);
    EXPECT_EQ(loadedWall->Corner, Components::SplineWallCorner::Round);
}

TEST_F(SplineSceneSerialization, StaleReflectedBlockIsDroppedWithAWarningInEitherOrder)
{
    ECS::World original;
    const auto originalHandle = Create();
    const auto originalEntity = Attach(original, originalHandle);
    const auto portable = Portable(original, originalEntity);
    for (const bool staleFirst : {true, false})
    {
        SCOPED_TRACE(staleFirst);
        const auto path = directory / (staleFirst ? "stale-first.scene" : "portable-first.scene");
        ASSERT_TRUE(Write(path, staleFirst ? StaleReflectedBlock(originalHandle) + portable
                                           : portable + StaleReflectedBlock(originalHandle)));
        std::vector<std::string> log;
        ECS::World loaded;
        {
            TestLog::ScopedEngineLogCapture capture(&log, Logger::LogLevel::Warning);
            ASSERT_TRUE(Load(loaded, path));
            Logger::Log::Flush();
        }
        EXPECT_EQ(TestLog::CountLinesContaining(log, "dropping 'SplineComponent' on 'curve'"), 1u);
        EXPECT_EQ(TestLog::CountLinesContaining(log, "saves the component as 'Spline'"), 1u);
        const auto entity = Find(loaded);
        ASSERT_TRUE(entity.IsValid());
        ASSERT_FALSE(Stored(loaded, entity) == originalHandle);
        EXPECT_EQ(Portable(loaded, entity), portable);
        const auto resaved = directory / "canonical.scene";
        ASSERT_TRUE(Scene::WriteSceneFile(loaded, resaved));
        EXPECT_EQ(Read(resaved).find("SplineComponent."), std::string::npos);
        EXPECT_EQ(Portable(original, originalEntity), portable);
    }
}

TEST_F(SplineSceneSerialization, RawHandleOnlyNeverAcquiresALiveSpline)
{
    const auto handle = Create();
    const auto path = directory / "raw-only.scene";
    ASSERT_TRUE(Write(path, StaleReflectedBlock(handle)));
    ECS::World loaded;
    ASSERT_TRUE(Load(loaded, path));
    const auto entity = Find(loaded);
    ASSERT_TRUE(entity.IsValid());
    EXPECT_FALSE(loaded.HasComponent<Components::SplineComponent>(entity));
    EXPECT_TRUE(SplineECS::SplineService::Get().IsValid(handle));
}

TEST_F(SplineSceneSerialization, ServiceHandleWordsAreTransientInReflection)
{
    const ECS::ComponentTypeId typeId = ECS::ComponentFieldRegistry::FindByName("SplineComponent");
    size_t transientFields = 0;
    for (const ECS::FieldInfo& field : ECS::ComponentFieldRegistry::Get(typeId))
    {
        const bool handleWord = field.Name == "SplineDataIndex" || field.Name == "SplineDataGeneration";
        EXPECT_EQ(ECS::HasAnyFlag(field.Flags, ECS::FieldFlags::Transient), handleWord) << field.Name;
        transientFields += handleWord ? 1u : 0u;
    }
    EXPECT_EQ(transientFields, 2u);

    // Reflection itself, independent of the registry's type claim: a synthesized schema for the
    // reflected name neither writes the handle nor applies one from a file.
    ECS::World world;
    const auto handle = Create();
    const auto entity = Attach(world, handle);
    const Scene::ReflectionSceneSchema reflected(typeId, "SplineComponent");
    std::vector<std::string> lines;
    reflected.Serialize(world, entity, Scene::SceneWriteContext::WithoutWorld(), lines);
    for (const auto& line : lines)
    {
        EXPECT_EQ(line.find("SplineDataIndex"), std::string::npos) << line;
        EXPECT_EQ(line.find("SplineDataGeneration"), std::string::npos) << line;
    }
    EXPECT_FALSE(lines.empty());
    const auto other = Create(50.f);
    std::string error;
    EXPECT_TRUE(reflected.ApplyProperty(world, entity, {}, "splinedataindex",
                                        std::to_string(other.Index()), &error)) << error;
    EXPECT_TRUE(reflected.ApplyProperty(world, entity, {}, "splinedatageneration",
                                        std::to_string(other.Generation()), &error)) << error;
    EXPECT_TRUE(Stored(world, entity) == handle);
}
// The network's saved state is the member kind and the override records; a record's Other is
// saved as the partner's scene id and names the partner again after the load, whichever
// handle the load gives it. A slot whose Rule is None stays empty.
TEST_F(SplineSceneSerialization, NetworkMemberAndOverridesRoundTripWithTheirPartner)
{
    ECS::World original;
    const auto square = original.Create(Components::MakeSceneEntityTag("square"),
        Components::SplineNetworkMember{Components::SplineNetworkMemberKind::Area}).GetHandle();
    Components::SplineNetworkOverrides overrides;
    overrides.Records[0] = {square, 12.5f, 40.25f, Components::SplineNodeRule::AtGrade};
    overrides.Records[3] = {square, 0.0f, 7.75f, Components::SplineNodeRule::Attach};
    original.Create(Components::MakeSceneEntityTag("lane"),
        Components::SplineNetworkMember{Components::SplineNetworkMemberKind::Road}, overrides);
    const auto path = directory / "network.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(original, path));
    const auto saved = Read(path);
    EXPECT_NE(saved.find("SplineNetworkMember."), std::string::npos) << saved;
    EXPECT_NE(saved.find("SplineNetworkOverrides."), std::string::npos) << saved;

    ECS::World loaded;
    loaded.Create(Components::MakeSceneEntityTag("padding"));
    ASSERT_TRUE(Load(loaded, path));
    const auto loadedSquare = Find(loaded, "square");
    const auto loadedLane = Find(loaded, "lane");
    ASSERT_TRUE(loadedSquare.IsValid());
    ASSERT_TRUE(loadedLane.IsValid());
    ASSERT_NE(loaded.GetComponent<Components::SplineNetworkMember>(loadedSquare), nullptr);
    EXPECT_EQ(loaded.GetComponent<Components::SplineNetworkMember>(loadedSquare)->Kind,
              Components::SplineNetworkMemberKind::Area);
    ASSERT_NE(loaded.GetComponent<Components::SplineNetworkMember>(loadedLane), nullptr);
    EXPECT_EQ(loaded.GetComponent<Components::SplineNetworkMember>(loadedLane)->Kind,
              Components::SplineNetworkMemberKind::Road);
    const auto* records = loaded.GetComponent<Components::SplineNetworkOverrides>(loadedLane);
    ASSERT_NE(records, nullptr);
    for (uint32 slot = 0; slot < Components::kMaxSplineNetworkOverrides; ++slot)
    {
        const Components::SplineNetworkOverride& record = records->Records[slot];
        if (slot != 0 && slot != 3)
        {
            EXPECT_EQ(record.Rule, Components::SplineNodeRule::None) << slot;
            continue;
        }
        EXPECT_EQ(record.Other, loadedSquare) << slot;
        EXPECT_EQ(record.ArcLengthMetres, overrides.Records[slot].ArcLengthMetres) << slot;
        EXPECT_EQ(record.OtherArcLengthMetres, overrides.Records[slot].OtherArcLengthMetres) << slot;
        EXPECT_EQ(record.Rule, overrides.Records[slot].Rule) << slot;
    }
}

// A paving saves its fields and its members; a member's Entity is saved as the member's scene
// id and names the member again after the load, whichever handle the load gives it.
TEST_F(SplineSceneSerialization, PavingRoundTripsItsFieldsAndMembers)
{
    ECS::World original;
    const auto bed = original.Create(Components::MakeSceneEntityTag("bed")).GetHandle();
    const auto lane = original.Create(Components::MakeSceneEntityTag("lane"),
        Components::SplineNetworkMember{Components::SplineNetworkMemberKind::Road}).GetHandle();
    Components::SplinePaving paved;
    paved.MemberCount = 2;
    paved.Members[0] = {bed, Components::SplinePavingMemberMode::Exclude};
    paved.Members[1] = {lane, Components::SplinePavingMemberMode::Ignore};
    paved.Seed = 7;
    paved.BorderWidth = 0.45f;
    paved.BorderHeight = 0.2f;
    paved.BorderCorner = Components::SplineWallCorner::Round;
    paved.Mouth = Components::SplinePavingMouth::Straight;
    paved.MouthRadius = 2.5f;
    paved.Seam = Components::SplinePavingSeam::StoneCourse;
    paved.SeamBandTiles = 3.5f;
    paved.SeamCourseWidth = 0.4f;
    paved.SeamCourseMaterial.Set(GUID::Derive(GUID::Null(), "test/seam-course"));
    paved.ConformTarget = Components::SplineConformTarget::Scene;
    paved.GroundAuthority = Components::SplineGroundAuthority::None;
    paved.CastShadows = false;
    original.Create(Components::MakeSceneEntityTag("square"),
        Components::SplineNetworkMember{Components::SplineNetworkMemberKind::Area}, paved);
    const auto path = directory / "paved.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(original, path));
    const std::string saved = Read(path);
    EXPECT_NE(saved.find("SplinePaving."), std::string::npos) << saved;

    ECS::World loaded;
    loaded.Create(Components::MakeSceneEntityTag("padding"));
    ASSERT_TRUE(Load(loaded, path));
    const auto loadedSquare = Find(loaded, "square");
    ASSERT_TRUE(loadedSquare.IsValid());
    const auto* reloaded = loaded.GetComponent<Components::SplinePaving>(loadedSquare);
    ASSERT_NE(reloaded, nullptr);
    Components::SplinePaving expected = paved;
    expected.Members[0].Entity = Find(loaded, "bed");
    expected.Members[1].Entity = Find(loaded, "lane");
    EXPECT_TRUE(expected.Members[0].Entity.IsValid());
    EXPECT_TRUE(expected.Members[1].Entity.IsValid());
    EXPECT_EQ(reloaded->MemberCount, expected.MemberCount);
    for (uint32 i = 0; i < Components::kMaxPavingMembers; ++i)
        EXPECT_EQ(reloaded->Members[i], expected.Members[i]) << i;
    EXPECT_EQ(reloaded->Seed, expected.Seed);
    EXPECT_EQ(reloaded->BorderWidth, expected.BorderWidth);
    EXPECT_EQ(reloaded->BorderHeight, expected.BorderHeight);
    EXPECT_EQ(reloaded->BorderCorner, expected.BorderCorner);
    EXPECT_EQ(reloaded->Mouth, expected.Mouth);
    EXPECT_EQ(reloaded->MouthRadius, expected.MouthRadius);
    EXPECT_EQ(reloaded->Seam, expected.Seam);
    EXPECT_EQ(reloaded->SeamBandTiles, expected.SeamBandTiles);
    EXPECT_EQ(reloaded->SeamCourseWidth, expected.SeamCourseWidth);
    EXPECT_EQ(reloaded->SeamCourseMaterial, expected.SeamCourseMaterial);
    EXPECT_EQ(reloaded->ConformTarget, expected.ConformTarget);
    EXPECT_EQ(reloaded->GroundAuthority, expected.GroundAuthority);
    EXPECT_EQ(reloaded->CastShadows, expected.CastShadows);
    EXPECT_EQ(reloaded->ReceiveShadows, expected.ReceiveShadows);
    EXPECT_TRUE(*reloaded == expected);
}

// A road saves its verge and loads it back; a scene saved with no verge lines loads with the verge off
// at its default size.
TEST_F(SplineSceneSerialization, ARoadsVergeRoundTripsAndASceneWithoutItLoadsWithItOff)
{
    ECS::World original;
    const auto entity = Attach(original, Create());
    Components::SplineExtrude road{};
    road.Verge = true;
    road.VergeWidth = 0.45f;
    road.VergeHeight = 0.2f;
    road.VergeMaterial.Set(GUID::Derive(GUID::Null(), "verge-test-material"));
    original.AddComponentImmediate(entity, road);
    const auto path = directory / "verge.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(original, path));

    ECS::World loaded;
    ASSERT_TRUE(Load(loaded, path));
    const auto reloaded = Find(loaded);
    ASSERT_TRUE(reloaded.IsValid());
    Stored(loaded, reloaded);
    const auto* loadedRoad = loaded.GetComponent<Components::SplineExtrude>(reloaded);
    ASSERT_NE(loadedRoad, nullptr);
    EXPECT_TRUE(*loadedRoad == road);

    std::string text = Read(path);
    for (const std::string_view field : {"Verge = ", "VergeWidth = ", "VergeHeight = ", "VergeMaterial = "})
    {
        const size_t line = text.find("SplineExtrude." + std::string(field));
        ASSERT_NE(line, std::string::npos) << field << "\n" << text;
        text.erase(line, text.find('\n', line) + 1u - line);
    }
    const auto barePath = directory / "verge-bare.scene";
    {
        std::ofstream file(barePath, std::ios::trunc);
        file << text;
    }
    ECS::World bare;
    ASSERT_TRUE(Load(bare, barePath));
    const auto bareEntity = Find(bare);
    ASSERT_TRUE(bareEntity.IsValid());
    Stored(bare, bareEntity);
    const auto* bareRoad = bare.GetComponent<Components::SplineExtrude>(bareEntity);
    ASSERT_NE(bareRoad, nullptr);
    const Components::SplineExtrude defaults{};
    EXPECT_FALSE(bareRoad->Verge);
    EXPECT_EQ(bareRoad->VergeWidth, defaults.VergeWidth);
    EXPECT_EQ(bareRoad->VergeHeight, defaults.VergeHeight);
    EXPECT_TRUE(bareRoad->VergeMaterial.IsNull());
}

// The spline block of the example scene OceanRibbonLookdev.scene loads as written: the count line
// first, then some fields of some points.
TEST_F(SplineSceneSerialization, ACommittedSplineBlockLoadsItsPointsAsWritten)
{
    const auto path = directory / "committed.scene";
    ASSERT_TRUE(Write(path, "Spline.enabled = true\nSpline.type = 0\nSpline.closed = false\n"
                            "Spline.defaultRadius = 2\nSpline.pointCount = 5\n"
                            "Spline.point0.position = (-5, 0, -100)\nSpline.point1.position = (-5, 0, -10)\n"
                            "Spline.point2.position = (10, 0, 20)\nSpline.point3.position = (10, 0, 100)\n"
                            "Spline.point4.position = (-10, 0, 330)\nSpline.point3.radius = 2.5\n"
                            "Spline.point4.radius = 9\n"));

    ECS::World loaded;
    ASSERT_TRUE(Load(loaded, path));
    const Spline::SplineData* data = LoadedSpline(loaded);
    ASSERT_NE(data, nullptr);
    ASSERT_EQ(data->Points.size(), 5u);
    ExpectPosition(*data, 0, -5, 0, -100);
    ExpectPosition(*data, 1, -5, 0, -10);
    ExpectPosition(*data, 2, 10, 0, 20);
    ExpectPosition(*data, 3, 10, 0, 100);
    ExpectPosition(*data, 4, -10, 0, 330);
    EXPECT_EQ(data->Points[3].Radius, 2.5f);
    EXPECT_EQ(data->Points[4].Radius, 9.0f);
}

struct BadPointIndex
{
    const char* Name;
    const char* Index;
};

class SplinePointIndexRefusal : public SplineSceneSerialization, public testing::WithParamInterface<BadPointIndex>
{
};

// A point line whose index is not a whole number is refused alone: the load report holds its line
// once with the fix, and the points of the other lines stay as written.
TEST_P(SplinePointIndexRefusal, IsReportedOnceAndChangesNoPoint)
{
    const std::string key = std::string("point") + GetParam().Index + ".position";
    const auto path = directory / "bad-index.scene";
    ASSERT_TRUE(Write(path, TwoPointsAndAPointLine(GetParam().Index)));

    ECS::World loaded;
    Scene::SceneReadOptions options;
    const Scene::SceneInstantiateResult result = Scene::ReadSceneInto(loaded, path, options);
    ASSERT_TRUE(result) << result.Error->message;

    const Spline::SplineData* data = LoadedSpline(loaded);
    ASSERT_NE(data, nullptr);
    EXPECT_EQ(data->Points.size(), 2u);
    ExpectPosition(*data, 0, 1, 2, 3);
    ExpectPosition(*data, 1, 4, 5, 6);

    ASSERT_EQ(result.Degradation.skips.size(), 1u);
    EXPECT_EQ(result.Degradation.skips[0].field, key);
    EXPECT_NE(result.Degradation.skips[0].message.find("from 0 to 932,066"), std::string::npos)
        << result.Degradation.skips[0].message;
}

std::string BadPointIndexName(const testing::TestParamInfo<BadPointIndex>& info)
{
    return info.param.Name;
}

INSTANTIATE_TEST_SUITE_P(Index, SplinePointIndexRefusal,
                         testing::Values(BadPointIndex{"NegativeSign", "-1"},
                                         BadPointIndex{"TrailingLetters", "1a"},
                                         BadPointIndex{"Empty", ""}),
                         BadPointIndexName);

// With no file, the schema refuses a point key that has no field and changes no point.
TEST_F(SplineSceneSerialization, APointKeyWithNoFieldIsRefusedByTheSchemaAndChangesNoPoint)
{
    ExpectTheSchemaRefuses("point3", "(7, 8, 9)", "point<N>.<field>");
}

class SplinePointIndexPastTheLimit : public SplineSceneSerialization,
                                     public testing::WithParamInterface<BadPointIndex>
{
};

// With no file, as the debug server and a version-control revert apply a line, the schema refuses a
// point index past the limit and changes no point.
TEST_P(SplinePointIndexPastTheLimit, IsRefusedByTheSchemaAndChangesNoPoint)
{
    ExpectTheSchemaRefuses(std::string("point") + GetParam().Index + ".position", "(7, 8, 9)", "from 0 to 932,066");
}

// A file whose point line names an index past the limit does not read: the error names that line.
TEST_P(SplinePointIndexPastTheLimit, StopsTheReadOfTheFile)
{
    const auto path = directory / "index-past-limit.scene";
    ASSERT_TRUE(Write(path, TwoPointsAndAPointLine(GetParam().Index)));
    ExpectTheReadStopsAt(path, path, 8);
}

INSTANTIATE_TEST_SUITE_P(Index, SplinePointIndexPastTheLimit,
                         testing::Values(BadPointIndex{"LargestUnsigned32", "4294967295"},
                                         BadPointIndex{"PastUnsigned32", "4294967296"},
                                         BadPointIndex{"PastPointLimit", "932067"}),
                         BadPointIndexName);

// With no file, the schema refuses a count above the limit and changes no point.
TEST_F(SplineSceneSerialization, ACountLineAboveThePointLimitIsRefusedByTheSchemaAndChangesNoPoint)
{
    ExpectTheSchemaRefuses("pointcount", "932068", "from 0 to 932,067");
}

// A file whose count line is above the limit does not read: the error names the count line.
TEST_F(SplineSceneSerialization, ACountLineAboveThePointLimitStopsTheReadOfTheFile)
{
    const auto path = directory / "count-past-limit.scene";
    ASSERT_TRUE(Write(path, "Spline.type = 2\nSpline.closed = false\nSpline.pointCount = 932068\n"
                            "Spline.point0.position = (1, 2, 3)\nSpline.point1.position = (4, 5, 6)\n"));
    ExpectTheReadStopsAt(path, path, 5);
}

// A prefab file with a count above the limit does not load: the scene that places it opens without the parts, and the
// load report names the prefab file and its count line.
TEST_F(SplineSceneSerialization, APrefabSourceAboveThePointLimitLeavesTheInstanceWithoutParts)
{
    ASSERT_TRUE(WriteText(directory / "long-curve.prefab", "[prefab version=1]\n[entity id=\"root\"]\nSpline.type = 2\n"
                                                           "Spline.pointCount = 932068\n"));
    const auto path = directory / "places-long-curve.scene";
    ASSERT_TRUE(WriteText(path, "[scene name=\"Spline prefab\" version=1]\n"
                                "[resource id=\"p\" path=\"long-curve.prefab\"]\n[prefab id=\"crate\" source=\"p\"]\n"));
    ECS::World world;
    const Scene::SceneInstantiateResult result = Scene::ReadSceneInto(world, path, {.ProjectRoot = directory});
    ASSERT_TRUE(result) << result.Error->message;
    EXPECT_EQ(LoadedSpline(world), nullptr);
    ASSERT_EQ(result.Degradation.skips.size(), 1u);
    const Scene::SceneDegradation::Skip& row = result.Degradation.skips.front();
    EXPECT_EQ(row.file, path);
    EXPECT_EQ(row.line, 3);
    EXPECT_NE(row.message.find(": long-curve.prefab:4: "), std::string::npos) << row.message;
    EXPECT_NE(row.message.find("Split the curve into two or more spline entities"), std::string::npos) << row.message;
}

// A changed field of a prefab instance that sets a count above the limit stops the read of the scene.
TEST_F(SplineSceneSerialization, AnInstanceCountAboveThePointLimitStopsTheReadOfTheScene)
{
    ASSERT_TRUE(WriteText(directory / "curve.prefab", "[prefab version=1]\n[entity id=\"root\"]\nSpline.type = 2\n"
                                                      "Spline.pointCount = 2\n"));
    const auto path = directory / "long-instance.scene";
    ASSERT_TRUE(WriteText(path, "[scene name=\"Spline instance\" version=1]\n"
                                "[resource id=\"p\" path=\"curve.prefab\"]\n[prefab id=\"crate\" source=\"p\"]\n"
                                "Spline.pointCount = 932068\n"));
    ExpectTheReadStopsAt(path, path, 4);
}

// A block longer than the 128 lines that the read checks on the stack is checked whole: a point line past
// the limit after 130 other lines stops the read at its own line.
TEST_F(SplineSceneSerialization, ALongBlockWithAPointLinePastTheLimitStopsTheReadOfTheFile)
{
    constexpr int kLinesBeforeIt = 130;
    std::string body;
    for (int index = 0; index < kLinesBeforeIt; ++index)
        body += "Spline.point" + std::to_string(index) + ".radius = 1\n";
    body += "Spline.point932067.position = (7, 8, 9)\n";
    const auto path = directory / "long-block.scene";
    ASSERT_TRUE(Write(path, body));
    ExpectTheReadStopsAt(path, path, kLinesBeforeIt + 3);
}

// A block at the point limit passes the validation of the file. The test reads the document and makes
// no world, so it allocates no point list.
TEST_F(SplineSceneSerialization, ABlockAtThePointLimitPassesTheValidation)
{
    const std::string text = "[scene name=\"Spline serialization\" version=1]\n[entity id=\"curve\"]\n"
                             "Spline.pointCount = 932067\nSpline.point932066.position = (1, 2, 3)\n";
    Scene::SceneDoc doc;
    std::string error;
    ASSERT_TRUE(Scene::ParseDocument(directory / "at-limit.scene", text, doc, &error)) << error;
    EXPECT_TRUE(Scene::ValidateDocument(doc, &error)) << error;
}

// A point line past the count grows the list to hold that point.
TEST_F(SplineSceneSerialization, APointLinePastTheCountGrowsTheListToIt)
{
    const auto path = directory / "grows.scene";
    ASSERT_TRUE(Write(path, TwoPointsAndAPointLine("5")));

    ECS::World loaded;
    Scene::SceneReadOptions options;
    const Scene::SceneInstantiateResult result = Scene::ReadSceneInto(loaded, path, options);
    ASSERT_TRUE(result) << result.Error->message;
    EXPECT_FALSE(result.Degradation.IsDegraded());

    const Spline::SplineData* data = LoadedSpline(loaded);
    ASSERT_NE(data, nullptr);
    ASSERT_EQ(data->Points.size(), 6u);
    ExpectPosition(*data, 0, 1, 2, 3);
    ExpectPosition(*data, 1, 4, 5, 6);
    ExpectPosition(*data, 5, 7, 8, 9);
}
} // namespace
