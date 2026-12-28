// A game export strips editor-only components from the scenes it stages (CookStagedContent runs
// StripEditorOnlyComponentsFromStagedScenes): the component's lines go, the entity stays.

#include "Assets/AssetRegistry.h"
#include "Assets/ParserRegistry.h"
#include "Assets/Parsers/SceneAssetParser.h"
#include "Components/Hierarchy.h"
#include "Components/Markup/Markup.h"
#include "Components/Measure/MeasureComponent.h"
#include "Components/Name.h"
#include "Components/SceneEntityTag.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Transform.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/ModuleRegistration.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Engine/Build/AssetCollector.h"
#include "Engine/Build/EditorOnlyComponentNames.h"
#include "Engine/Build/SceneExportStrip.h"
#include "Engine/Build/StagedAssetCook.h"
#include "Engine/Build/TexturePackageCook.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"
#include "ScopedGameModule.h"
#include "SplineECS/SplineService.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;

namespace
{

std::string ReadText(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

ECS::EntityHandle FindByTag(ECS::World& world, std::string_view tag)
{
    ECS::EntityHandle found{};
    world.Query<ECS::Read<Components::SceneEntityTag>>().Each(
        [&](ECS::EntityHandle entity, const Components::SceneEntityTag& entityTag)
        {
            if (entityTag.View() == tag)
                found = entity;
        });
    return found;
}

bool NeverCancelled()
{
    return false;
}

// The lines of `text` that start with none of `prefixes`, in order, byte for byte.
std::string WithoutLines(const std::string& text, std::initializer_list<std::string_view> prefixes)
{
    std::string out;
    size_t start = 0;
    while (start < text.size())
    {
        const size_t end = text.find('\n', start);
        const size_t next = end == std::string::npos ? text.size() : end + 1;
        const std::string_view line(text.data() + start, next - start);
        const bool dropped = std::any_of(prefixes.begin(), prefixes.end(), [line](std::string_view prefix)
                                         { return line.substr(0, prefix.size()) == prefix; });
        if (!dropped)
            out.append(line);
        start = next;
    }
    return out;
}

struct SceneExportStripFallbackProbe
{
    int Value = 0;
};

class SceneExportStripFallbackSchema final : public Scene::ISceneComponentSchema
{
  public:
    static constexpr std::string_view kToken = "SceneExportStripFallbackProbe";

    std::string_view GetComponentName() const override { return kToken; }
    ECS::ComponentTypeId GetOwnedComponentType() const override
    {
        return ECS::GetComponentTypeId<SceneExportStripFallbackProbe>();
    }

    void Serialize(const ECS::World&, ECS::EntityHandle, const Scene::SceneWriteContext&,
                   std::vector<std::string>&) const override
    {
    }

    bool ApplyProperty(ECS::World&, ECS::EntityHandle, const Scene::SceneReadContext&, std::string_view,
                       std::string_view, std::string*) const override
    {
        return true;
    }
};

class ScopedSceneExportStripFallbackRegistration
{
  public:
    ScopedSceneExportStripFallbackRegistration()
        : m_TypeId(ECS::GetComponentTypeId<SceneExportStripFallbackProbe>())
    {
        ECS::ComponentRegistry::RegisterComponent<SceneExportStripFallbackProbe>(
            std::string(ECS::ComponentTypeName<SceneExportStripFallbackProbe>()));
        ECS::ComponentFieldRegistry::Register(m_TypeId, {});
        ECS::ComponentFieldRegistry::SetComponentEditorOnly(m_TypeId);
        const ECS::ActiveRegistrationModuleScope moduleScope(kModule, 1);
        Scene::SceneSchemaRegistry::Register(std::make_unique<SceneExportStripFallbackSchema>());
    }

    ~ScopedSceneExportStripFallbackRegistration()
    {
        Scene::SceneSchemaRegistry::PurgeModuleSchemas(kModule, 1);
        ECS::ComponentFieldRegistry::UnregisterForTests(m_TypeId);
        ECS::ComponentRegistry::UnregisterComponentForTests(m_TypeId);
    }

    ScopedSceneExportStripFallbackRegistration(const ScopedSceneExportStripFallbackRegistration&) = delete;
    ScopedSceneExportStripFallbackRegistration& operator=(const ScopedSceneExportStripFallbackRegistration&) = delete;

    ECS::ComponentTypeId TypeId() const { return m_TypeId; }

  private:
    static constexpr std::string_view kModule = "SceneExportStripFallbackTestModule";
    ECS::ComponentTypeId m_TypeId = 0;
};

} // namespace

// A Measure marker a user dropped on a prop, saved by the editor's own writer: the export keeps
// the prop, its name and its child, and drops only the marker's lines. A mark-up keeps only its
// entity and transform. Every other line ships byte for byte.
TEST(SceneExportStrip, ExportKeepsAPropAndItsChildWithoutTheMeasureOnIt)
{
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "ge_scene_export_strip";
    std::filesystem::remove_all(root);
    const std::filesystem::path relative = "Assets/Scenes/Yard.scene";
    std::filesystem::create_directories((root / relative).parent_path());
    {
        ECS::World authoredWorld;
        const ECS::EntityHandle crate = authoredWorld.CreateEntity();
        authoredWorld.AddComponentImmediate(crate, Components::MakeSceneEntityTag("crate"));
        authoredWorld.AddComponentImmediate(crate, Components::Name{"Crate"});
        Components::MeasureComponent measure{};
        measure.End = Mathematics::WorldPosition{2.0, 0.0, 0.0};
        authoredWorld.AddComponentImmediate(crate, measure);
        const ECS::EntityHandle lid = authoredWorld.CreateEntity();
        authoredWorld.AddComponentImmediate(lid, Components::MakeSceneEntityTag("lid"));
        authoredWorld.AddComponentImmediate(lid, Components::Parent{crate});
        const ECS::EntityHandle lake = authoredWorld.CreateEntity();
        authoredWorld.AddComponentImmediate(lake, Components::MakeSceneEntityTag("lake"));
        authoredWorld.AddComponentImmediate(lake, Components::Name{"Lake Shore"});
        authoredWorld.AddComponentImmediate(lake, Components::Markup{});
        authoredWorld.AddComponentImmediate(lake, Components::MarkupVolume{});
        ASSERT_TRUE(Scene::WriteSceneFile(authoredWorld, root / relative));
    }
    const std::string authored = ReadText(root / relative);
    ASSERT_NE(authored.find("\nMeasure."), std::string::npos) << authored;
    ASSERT_NE(authored.find("parent=\"crate\""), std::string::npos) << authored;
    ASSERT_NE(authored.find("\nMarkupVolume."), std::string::npos) << authored;

    AssetManifest manifest;
    AssetManifestEntry entry;
    entry.guid = GUID::Generate();
    entry.type = AssetType::Scene;
    entry.sourcePath = std::filesystem::path("C:/Project") / relative;
    entry.outputPath = relative;
    // The collection's record of the scene's edges: the strip reads none of them.
    entry.dependencyEdges.emplace();
    manifest.entries.push_back(entry);

    ParserRegistry parsers;
    ASSERT_TRUE(parsers.Initialize());
    AssetRegistry registry;
    TexturePackageCookStats textureStats;
    std::vector<std::filesystem::path> replacedTextureSources;
    std::string error;
    ASSERT_TRUE(CookStagedContent(root, manifest, registry, parsers, EditorOnlyComponentNames::OfRegisteredComponents(),
                                  /*textureWorkers=*/nullptr, /*manifestParsePool=*/nullptr,
                                  NeverCancelled, textureStats, replacedTextureSources, error))
        << error;
    EXPECT_EQ(ReadText(root / relative),
              WithoutLines(authored, {"Measure.", "Markup.", "MarkupVolume.", "Name.value = \"Lake Shore\""}));

    ECS::World world;
    ASSERT_TRUE(Scene::ReadSceneInto(world, root / relative, Scene::SceneReadOptions{}));
    const ECS::EntityHandle crate = FindByTag(world, "crate");
    const ECS::EntityHandle lid = FindByTag(world, "lid");
    ASSERT_TRUE(crate.IsValid());
    ASSERT_TRUE(lid.IsValid());
    EXPECT_FALSE(world.HasComponent<Components::MeasureComponent>(crate));
    ASSERT_NE(world.GetComponent<Components::Name>(crate), nullptr);
    EXPECT_EQ(world.GetComponent<Components::Name>(crate)->View(), "Crate");
    const auto* parent = world.GetComponent<Components::Parent>(lid);
    ASSERT_NE(parent, nullptr);
    EXPECT_EQ(parent->Entity, crate);
    const ECS::EntityHandle lake = FindByTag(world, "lake");
    ASSERT_TRUE(lake.IsValid());
    EXPECT_FALSE(world.HasComponent<Components::Markup>(lake));
    EXPECT_FALSE(world.HasComponent<Components::MarkupVolume>(lake));

    std::filesystem::remove_all(root);
}

// The cook decides which terrain heightmap sources ship from the edges the collection read from each scene and
// prefab. A scene entry that carries none fails the build, and the error names the file.
TEST(SceneExportStrip, ASceneEntryWithoutItsDependencyRecordFailsTheBuildAndNamesTheFile)
{
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "ge_scene_export_no_record";
    std::filesystem::remove_all(root);
    const std::filesystem::path relative = "Assets/Scenes/Bare.scene";
    std::filesystem::create_directories((root / relative).parent_path());
    std::ofstream(root / relative) << "[scene name=\"Bare\" version=1]\n";

    AssetManifest manifest;
    AssetManifestEntry entry;
    entry.guid = GUID::Generate();
    entry.type = AssetType::Scene;
    entry.sourcePath = std::filesystem::path("C:/Project") / relative;
    entry.outputPath = relative;
    manifest.entries.push_back(entry);

    ParserRegistry parsers;
    ASSERT_TRUE(parsers.Initialize());
    AssetRegistry registry;
    TexturePackageCookStats textureStats;
    std::vector<std::filesystem::path> replacedTextureSources;
    std::string error;
    EXPECT_FALSE(CookStagedContent(root, manifest, registry, parsers,
                                   EditorOnlyComponentNames::OfRegisteredComponents(),
                                   /*textureWorkers=*/nullptr, /*manifestParsePool=*/nullptr,
                                   NeverCancelled, textureStats, replacedTextureSources, error));
    EXPECT_NE(error.find("Scenes/Bare.scene"), std::string::npos) << error;

    std::filesystem::remove_all(root);
}

// On an entity that carries a mark-up, its title and its spline are conversation and shape:
// they go with it, and its transform stays; the reader matches component tokens ignoring case,
// and so does the strip. The same components on scene content ship. A prefab instance's
// removal (`-C`) and addition (`+C`) of an editor-only component go as its field lines do, at the
// root and at an address under it; a removed child (`-entity address`) stays.
TEST(SceneExportStrip, AMarkupEntityLosesItsTitleAndSplineAndSceneContentKeepsThem)
{
    const std::string authored =
        "[entity id=\"lake\"]\n"
        "Markup.status = Proposed\n"
        "Name.value = \"Lake\"\n"
        "Spline.pointCount = 3\n"
        "Transform.position = (40, 0, 12)\n"
        "\n"
        "[entity id=\"pond\"]\n"
        "markup.status = Proposed\n"
        "name.value = \"Pond\"\n"
        "\n"
        "[entity id=\"road\"]\n"
        "Name.value = \"Road\"\n"
        "Spline.pointCount = 5\n"
        "\n"
        "[prefab id=\"cart\" source=\"r_cart\"]\n"
        "-Measure\n"
        "Measure.start = (0, 0, 0)\n"
        "Transform.position = (3, 0, 3)\n"
        "\n"
        "[prefab id=\"barrow\" source=\"r_barrow\"]\n"
        "+Measure\n"
        "+lid/Measure\n"
        "lid/Measure.start = (0, 0, 0)\n"
        "-wheel.hub/Measure\n"
        "-entity handle\n"
        "Transform.position = (5, 0, 5)\n";

    const std::string exported = SceneAssetParser::StripEditorOnlyComponents(
        authored, [](std::string_view component) { return component == "Measure"; });

    EXPECT_EQ(exported,
              "[entity id=\"lake\"]\n"
              "Markup.status = Proposed\n"
              "Transform.position = (40, 0, 12)\n"
              "\n"
              "[entity id=\"pond\"]\n"
              "markup.status = Proposed\n"
              "\n"
              "[entity id=\"road\"]\n"
              "Name.value = \"Road\"\n"
              "Spline.pointCount = 5\n"
              "\n"
              "[prefab id=\"cart\" source=\"r_cart\"]\n"
              "Transform.position = (3, 0, 3)\n"
              "\n"
              "[prefab id=\"barrow\" source=\"r_barrow\"]\n"
              "-entity handle\n"
              "Transform.position = (5, 0, 5)\n");
}

// The strip reads an entity header as the scene load reads it: a bare id and a type word in another
// letter case make an entity, so its editor-only component goes and its other components ship.
TEST(SceneExportStrip, AnEntityWithABareIdOrATypeWordInAnotherCaseLosesItsEditorOnlyComponent)
{
    const std::string exported = SceneAssetParser::StripEditorOnlyComponents(
        "[entity id=\"control\"]\n"
        "Measure.start = (0, 0, 0)\n"
        "Transform.position = (1, 0, 1)\n"
        "\n"
        "[entity id=bare]\n"
        "Measure.start = (0, 0, 0)\n"
        "Transform.position = (2, 0, 2)\n"
        "\n"
        "[Entity id=\"upper\"]\n"
        "Measure.start = (0, 0, 0)\n"
        "Transform.position = (3, 0, 3)\n",
        [](std::string_view component) { return component == "Measure"; });

    EXPECT_EQ(exported,
              "[entity id=\"control\"]\n"
              "Transform.position = (1, 0, 1)\n"
              "\n"
              "[entity id=bare]\n"
              "Transform.position = (2, 0, 2)\n"
              "\n"
              "[Entity id=\"upper\"]\n"
              "Transform.position = (3, 0, 3)\n");
}

// A region mark-up, saved by the editor's own writer, leaves nothing in an export but its
// entity and transform: its MarkupRegion (height and members), its outline spline and its
// title go with its Markup, and so does the lake it excludes.
TEST(SceneExportStrip, ARegionLeavesOnlyItsEntityAndTransform)
{
    const bool ownsSplines = !SplineECS::SplineService::IsInitialized();
    if (ownsSplines)
        SplineECS::SplineService::Initialize();
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "ge_scene_export_strip_region";
    std::filesystem::remove_all(root);
    const std::filesystem::path relative = "Assets/Scenes/Forest.scene";
    std::filesystem::create_directories((root / relative).parent_path());
    {
        ECS::World authoredWorld;
        const ECS::EntityHandle lake = authoredWorld.CreateEntity();
        authoredWorld.AddComponentImmediate(lake, Components::MakeSceneEntityTag("lake"));
        authoredWorld.AddComponentImmediate(lake, Components::Markup{});
        authoredWorld.AddComponentImmediate(lake, Components::MarkupVolume{Components::MarkupVolumeShape::Sphere, {}});
        const ECS::EntityHandle forest = authoredWorld.CreateEntity();
        authoredWorld.AddComponentImmediate(forest, Components::MakeSceneEntityTag("forest"));
        authoredWorld.AddComponentImmediate(forest, Components::Name{"Forest"});
        authoredWorld.AddComponentImmediate(
            forest, Components::Transform::FromTRS(Mathematics::WorldPosition{45.0, 0.0, 30.0}, Mathematics::Quaternion::Identity(),
                                                   Mathematics::Vector3(1.0f, 1.0f, 1.0f)));
        authoredWorld.AddComponentImmediate(forest, Components::Markup{});
        SplineECS::SplineService& splines = SplineECS::SplineService::Get();
        const SplineECS::SplineHandle handle = splines.CreateSpline(Spline::SplineType::Linear, true);
        for (const Mathematics::Vector3& knot : {Mathematics::Vector3(0.0f, 0.0f, 0.0f), Mathematics::Vector3(90.0f, 0.0f, 0.0f),
                                                 Mathematics::Vector3(0.0f, 0.0f, 90.0f)})
            splines.GetSplineData(handle)->AddPoint(knot, 0.0f);
        Components::SplineComponent spline{};
        spline.SplineDataIndex = handle.Index();
        spline.SplineDataGeneration = handle.Generation();
        authoredWorld.AddComponentImmediate(forest, spline);
        Components::MarkupRegion region{};
        region.MemberCount = 1;
        region.Members[0] = {lake, Components::MarkupMemberMode::Exclude};
        authoredWorld.AddComponentImmediate(forest, region);
        ASSERT_TRUE(Scene::WriteSceneFile(authoredWorld, root / relative));
    }
    const std::string authored = ReadText(root / relative);
    ASSERT_NE(authored.find("\nMarkupRegion.member0 = exclude \"lake\""), std::string::npos) << authored;
    ASSERT_NE(authored.find("\nSpline.closed = true"), std::string::npos) << authored;
    ASSERT_NE(authored.find("\nTransform."), std::string::npos) << authored;

    AssetManifest manifest;
    AssetManifestEntry entry;
    entry.guid = GUID::Generate();
    entry.type = AssetType::Scene;
    entry.sourcePath = std::filesystem::path("C:/Project") / relative;
    entry.outputPath = relative;
    // The collection's record of the scene's edges: the strip reads none of them.
    entry.dependencyEdges.emplace();
    manifest.entries.push_back(entry);
    ParserRegistry parsers;
    ASSERT_TRUE(parsers.Initialize());
    AssetRegistry registry;
    TexturePackageCookStats textureStats;
    std::vector<std::filesystem::path> replacedTextureSources;
    std::string error;
    ASSERT_TRUE(CookStagedContent(root, manifest, registry, parsers, EditorOnlyComponentNames::OfRegisteredComponents(),
                                  /*textureWorkers=*/nullptr, /*manifestParsePool=*/nullptr,
                                  NeverCancelled, textureStats, replacedTextureSources, error))
        << error;
    EXPECT_EQ(ReadText(root / relative),
              WithoutLines(authored, {"Markup.", "MarkupVolume.", "MarkupRegion.", "Spline.", "Name.value = \"Forest\""}));
    const std::string exported = ReadText(root / relative);
    EXPECT_EQ(exported.find("Markup"), std::string::npos) << exported;
    EXPECT_EQ(exported.find("Spline."), std::string::npos) << exported;
    EXPECT_NE(exported.find("Transform."), std::string::npos) << exported;

    std::filesystem::remove_all(root);
    if (ownsSplines)
        SplineECS::SplineService::Shutdown();
}

// In a [prefab] override section, markup-owned Name and Spline lines are stripped only for
// addresses carrying Markup, leaving non-markup sibling overrides and -Markup targets intact.
TEST(SceneExportStrip, APrefabOverrideSectionStripsMarkupOwnedLinesOnlyAtAddressesCarryingMarkup)
{
    const std::string authored =
        "[prefab id=\"inst\" source=\"r_area\"]\n"
        "+note/Markup\n"
        "note/Name.value = \"Note\"\n"
        "note/Spline.pointCount = 3\n"
        "note/Transform.position = (1, 0, 0)\n"
        "-removed/Markup\n"
        "removed/Name.value = \"Kept After Removal\"\n"
        "removed/Spline.pointCount = 4\n"
        "spaced/Markup .status = \"Proposed\"\n"
        "spaced/Name .value = \"Spaced Note\"\n"
        "a.b/Markup. = 1\n"
        "a.b/Name.value = \"Malformed Markup Ignored\"\n"
        "road/Name.value = \"Road\"\n"
        "road/Spline.pointCount = 5\n"
        "Name.value = \"Root\"\n"
        "\n"
        "[prefab id=\"root_markup\" source=\"r_area\"]\n"
        "+Markup\n"
        "Name.value = \"Root Note\"\n"
        "Spline.pointCount = 2\n"
        "road/Name.value = \"Sibling Road\"\n"
        "\n"
        "[prefab id=\"many_markups\" source=\"r_area\"]\n"
        "+m0/Markup\n"
        "m0/Name.value = \"M0\"\n"
        "+m1/Markup\n"
        "m1/Name.value = \"M1\"\n"
        "+m2/Markup\n"
        "m2/Name.value = \"M2\"\n"
        "+m3/Markup\n"
        "m3/Name.value = \"M3\"\n"
        "+m4/Markup\n"
        "m4/Name.value = \"M4\"\n"
        "keep/Name.value = \"Keep\"\n";

    const std::string exported = SceneAssetParser::StripEditorOnlyComponents(
        authored, [](std::string_view component) { return component == "Markup"; });

    EXPECT_EQ(exported,
              "[prefab id=\"inst\" source=\"r_area\"]\n"
              "note/Transform.position = (1, 0, 0)\n"
              "removed/Name.value = \"Kept After Removal\"\n"
              "removed/Spline.pointCount = 4\n"
              "a.b/Markup. = 1\n"
              "a.b/Name.value = \"Malformed Markup Ignored\"\n"
              "road/Name.value = \"Road\"\n"
              "road/Spline.pointCount = 5\n"
              "Name.value = \"Root\"\n"
              "\n"
              "[prefab id=\"root_markup\" source=\"r_area\"]\n"
              "road/Name.value = \"Sibling Road\"\n"
              "\n"
              "[prefab id=\"many_markups\" source=\"r_area\"]\n"
              "keep/Name.value = \"Keep\"\n");
}

// The field tables have no name for the component of the schema. The schema states its type, so export stripping
// drops its lines and prefab overrides in any letter case while keeping Transform.
TEST(SceneExportStrip, AHandWrittenSchemaWithoutAFieldNameIndexEntryIsStrippedWhenEditorOnly)
{
    {
        const ScopedSceneExportStripFallbackRegistration registration;
        const Scene::ISceneComponentSchema* schema =
            Scene::SceneSchemaRegistry::Find(SceneExportStripFallbackSchema::kToken);
        ASSERT_NE(schema, nullptr);
        EXPECT_EQ(ECS::ComponentFieldRegistry::FindByName(schema->GetComponentName()), 0u);
        EXPECT_TRUE(ECS::ComponentFieldRegistry::IsComponentEditorOnly(registration.TypeId()));

        const TestUtils::ScopedTempDir root(
            TestUtils::MakeUniqueTempDirectory("ge_scene_export_strip_fallback"));
        const std::filesystem::path relative = "Assets/Scenes/Fallback.scene";
        const std::filesystem::path stagedPath = root.Path() / relative;
        std::filesystem::create_directories(stagedPath.parent_path());
        {
            std::ofstream out(stagedPath, std::ios::binary | std::ios::trunc);
            out << "[scene name=\"Fallback\" version=1]\n"
                   "[entity id=\"prop\"]\n"
                   "SceneExportStripFallbackProbe.field = 1\n"
                   "Transform.position = (1, 2, 3)\n"
                   "\n"
                   "[entity id=\"lower\"]\n"
                   "sceneexportstripfallbackprobe.field = 2\n"
                   "Transform.position = (4, 5, 6)\n"
                   "\n"
                   "[prefab id=\"inst\" source=\"r_prop\"]\n"
                   "+SceneExportStripFallbackProbe\n"
                   "SceneExportStripFallbackProbe.field = 1\n"
                   "-child/sceneexportstripfallbackprobe\n"
                   "child/sceneexportstripfallbackprobe.field = 3\n"
                   "Transform.position = (7, 8, 9)\n";
            ASSERT_TRUE(out.good());
        }

        AssetManifest manifest;
        AssetManifestEntry entry;
        entry.guid = GUID::Generate();
        entry.type = AssetType::Scene;
        entry.sourcePath = std::filesystem::path("Project") / relative;
        entry.outputPath = relative;
        manifest.entries.push_back(entry);

        std::string error;
        ASSERT_TRUE(StripEditorOnlyComponentsFromStagedScenes(
            root.Path(), manifest, EditorOnlyComponentNames::OfRegisteredComponents(), NeverCancelled, error)) << error;
        EXPECT_TRUE(error.empty());

        const std::string expected =
            "[scene name=\"Fallback\" version=1]\n"
            "[entity id=\"prop\"]\n"
            "Transform.position = (1, 2, 3)\n"
            "\n"
            "[entity id=\"lower\"]\n"
            "Transform.position = (4, 5, 6)\n"
            "\n"
            "[prefab id=\"inst\" source=\"r_prop\"]\n"
            "Transform.position = (7, 8, 9)\n";
        EXPECT_EQ(ReadText(stagedPath), expected);
    }
    EXPECT_EQ(Scene::SceneSchemaRegistry::Find(SceneExportStripFallbackSchema::kToken), nullptr);
}

// Two components of a game have one short name, and one of them is editor-only. The export drops the lines with its full
// name, and leaves the other component and the short name, which means neither of them. When both are editor-only, the
// lines with the short name go too.
TEST(SceneExportStrip, OfTwoComponentsWithOneShortNameOnlyTheEditorOnlyOneLeaves)
{
    const TestUtils::ScopedGameModule game;
    ECS::ComponentFieldRegistry::SetComponentEditorOnly(game.AddComponent("StripNotes::StripShared").Id());
    (void)game.AddComponent("StripCombat::StripShared");
    ECS::ComponentFieldRegistry::SetComponentEditorOnly(game.AddComponent("StripNotes::StripBoth").Id());
    ECS::ComponentFieldRegistry::SetComponentEditorOnly(game.AddComponent("StripPlans::StripBoth").Id());
    const EditorOnlyComponentNames editorOnly = EditorOnlyComponentNames::OfRegisteredComponents();
    const std::string exported = SceneAssetParser::StripEditorOnlyComponents(
        "[scene name=\"Strip\" version=1]\n"
        "[entity id=\"prop\"]\n"
        "StripNotes::StripShared.Value = 1\n"
        "StripCombat::StripShared.Value = 2\n"
        "StripBoth.Value = 4\n"
        "[prefab id=\"inst\" source=\"r_prop\"]\n"
        "+lid/stripnotes::stripshared\n"
        "-lid/StripNotes.StripShared\n"
        "+lid/StripCombat::StripShared\n"
        "StripShared.Value = 3\n",
        [&editorOnly](std::string_view component) { return editorOnly.Contains(component); });
    EXPECT_EQ(exported, "[scene name=\"Strip\" version=1]\n"
                        "[entity id=\"prop\"]\n"
                        "StripCombat::StripShared.Value = 2\n"
                        "[prefab id=\"inst\" source=\"r_prop\"]\n"
                        "+lid/StripCombat::StripShared\n"
                        "StripShared.Value = 3\n");
}
