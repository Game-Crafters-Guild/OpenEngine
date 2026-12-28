// A line that a load refuses (a value of the wrong form, a name from a newer build) comes back at the next save, for
// each component type that a save writes. When a save cannot keep it, the load report says so, and the save writes no
// other value for the field. A good line of the component is in the saved file too, or the load report says that a save
// loses it.

#include "Components/Name.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/Component/ComponentTypeName.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/ModuleRegistration.h"
#include "MarkupECS/MarkupService.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"
#include "SplineECS/SplineService.h"
#include "TerrainGrass/Scene/TerrainGrassSceneSchemas.h"
#include "TestTempDir.h"
#include "Types/StringUtils.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{

// No field reads this text as a value.
constexpr std::string_view kUnreadable = "@@";

// The readers of these fields take any text, so the load refuses no line of them.
const std::set<std::string> kFieldsThatTakeAnyText = {
    "ValueCurve.shape",
    "Camera.autoExposureCompensationCurve",
    "SkyEnvironment.SunPath",
    "SkyEnvironment.SunIlluminanceSource",
    "SkyEnvironment.SunIlluminanceCurve",
    "SkyEnvironment.GroundBrightnessCurve",
    "SkyEnvironment.BelowHorizonBlendSharpnessCurve",
    "SkyEnvironment.BelowHorizonDarknessCurve",
    "SkyEnvironment.GroundHorizonCosWidthCurve",
    "SkyEnvironment.GroundHorizonNightCosWidthCurve",
};

// To have the tag is its value: a load that added it for a refused line would switch the object off.
constexpr std::string_view kSwitchOfAnObject = "Disabled.present";
// A save numbers the objects of a level again, so it writes its own value, or none where the sections tell the order.
constexpr std::string_view kOrderThatASaveWrites = "HierarchyOrder.order";

// The lines of the values that a store beside the component holds: a component with its defaults has none.
const std::map<std::string, std::vector<std::string>> kStoredValues = {
    {"Spline", {"Spline.type = 2", "Spline.closed = true", "Spline.pointCount = 2",
                "Spline.point0.position = (1, 2, 3)", "Spline.point1.radius = 4"}},
    {"AiGroup", {"AiGroup.planCells = 2", "AiGroup.plan = [1, 2]", "AiGroup.records = []"}},
    {"Markup", {"Markup.status = \"Requested\"", "Markup.description = \"a\"", "Markup.tag0 = \"b\"",
                "Markup.entry0 = Comment|User|5|\"\"|\"c\""}},
};

std::string FieldOf(const std::string& line)
{
    return line.substr(0, line.find(" = "));
}

std::string PropertyOf(const std::string& line)
{
    const std::string field = FieldOf(line);
    return ToLowerAscii(field.substr(field.find('.') + 1));
}

// The lines that `schema` writes for the component as it is: those of a scene, or every field, empty references too.
std::vector<std::string> LinesOf(const ECS::World& world, ECS::EntityHandle entity,
                                 const Scene::ISceneComponentSchema& schema, bool everyField)
{
    Scene::SceneWriteContext context = Scene::SceneWriteContext::WithoutWorld();
    context.WriteEveryField = everyField;
    std::vector<std::string> lines;
    schema.Serialize(world, entity, context, lines);
    std::erase_if(lines, [](const std::string& line) { return line.find(" = ") == std::string::npos; });
    return lines;
}

// Gives each field of the component another value than its default, where one of a few usual values is another one.
// A save writes some lines only beside a value of another line: the radius of a planet beside the domain of a sphere,
// the lines of a rule beside the count of the rules. A value that adds lines is taken before any other, so the lines
// that depend on it get their values too. Returns the fields that have another value now.
std::set<std::string> ChangeEachField(ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId type,
                                      const Scene::ISceneComponentSchema& schema)
{
    std::set<std::string> visited;
    std::set<std::string> changed;
    const auto next = [&]() -> std::string
    {
        for (const std::string& line : LinesOf(world, entity, schema, /*everyField=*/true))
            if (visited.insert(FieldOf(line)).second)
                return line;
        return {};
    };
    for (std::string line = next(); !line.empty(); line = next())
    {
        std::vector<std::uint8_t> before;
        world.CaptureComponentBytes(entity, type, before);
        const std::size_t linesBefore = LinesOf(world, entity, schema, /*everyField=*/false).size();
        std::vector<std::uint8_t> taken;
        for (const char* value : {"1", "2", "0.5", "true", "false", "Custom", "(1, 2, 3)"})
        {
            std::string error;
            std::vector<std::uint8_t> after;
            if (!schema.ApplyProperty(world, entity, {}, PropertyOf(line), value, &error) ||
                !world.CaptureComponentBytes(entity, type, after) || after == before)
                continue;
            const std::size_t linesAfter = LinesOf(world, entity, schema, /*everyField=*/false).size();
            world.ApplyComponentBytesImmediate(entity, type, before);
            if (linesAfter > linesBefore)
            {
                taken = after;
                break;
            }
            if (taken.empty() && linesAfter == linesBefore)
                taken = after;
        }
        if (taken.empty())
            continue;
        world.ApplyComponentBytesImmediate(entity, type, taken);
        changed.insert(FieldOf(line));
    }
    return changed;
}

struct RefusedLine
{
    std::string Field; // "Token.property"
    // Lines of the same component that the load reads: they add the component and its stored values.
    std::vector<std::string> GoodLines;
    // The fields of the good lines that have another value than the default.
    std::set<std::string> ChangedFields;
    bool DefaultsWriteIt = false;
};

// One row for each line that a save can write of each component, empty references included.
std::vector<RefusedLine> OneRefusedLineForEachField()
{
    // A component with hundreds of slots keeps its defaults, and gets one good line beside each refused one.
    constexpr std::size_t kMostLines = 200;
    std::vector<RefusedLine> refused;
    for (const ECS::ComponentTypeId type : Scene::SceneSchemaRegistry::GetSavedComponentTypes())
    {
        const std::string token(Scene::SceneSchemaRegistry::SchemaTokenForComponentType(type));
        const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find(token);
        ECS::World world;
        const ECS::EntityHandle entity = world.CreateEntity();
        std::string error;
        const bool added = schema->AddDefault(world, entity, &error);
        if (!added)
            ECS::ComponentFactory::Create(world, entity, type);

        const std::vector<std::string> written = LinesOf(world, entity, *schema, /*everyField=*/false);
        std::set<std::string> writtenFields;
        std::ranges::transform(written, std::inserter(writtenFields, writtenFields.end()), FieldOf);

        std::vector<std::string> lines = LinesOf(world, entity, *schema, /*everyField=*/true);
        const auto storedValues = kStoredValues.find(token);
        const std::vector<std::string> stored =
            storedValues == kStoredValues.end() ? std::vector<std::string>{} : storedValues->second;
        std::set<std::string> changed;
        if (stored.empty() && lines.size() <= kMostLines)
        {
            changed = ChangeEachField(world, entity, type, *schema);
            lines = LinesOf(world, entity, *schema, /*everyField=*/true);
        }
        for (const std::string& line : stored)
        {
            changed.insert(FieldOf(line));
            std::erase_if(lines, [&](const std::string& other) { return FieldOf(other) == FieldOf(line); });
            lines.push_back(line);
        }
        for (const std::string& line : lines)
        {
            const auto isOther = [&](const std::string& other) { return FieldOf(other) != FieldOf(line); };
            RefusedLine row{FieldOf(line), {}, changed, added && writtenFields.contains(FieldOf(line))};
            std::ranges::copy_if(stored.empty() ? lines : stored, std::back_inserter(row.GoodLines), isOther);
            if (row.GoodLines.size() > kMostLines)
                row.GoodLines.resize(1);
            refused.push_back(std::move(row));
        }
    }
    return refused;
}

class SceneRefusedLine : public testing::Test
{
protected:
    TestUtils::ScopedTempDir m_Directory{TestUtils::MakeUniqueTempDirectory("SceneRefusedLine")};
    bool m_StartedSplines = false;
    bool m_StartedMarkup = false;

    void SetUp() override
    {
        Scene::EnsureBuiltInSchemasRegistered();
        m_StartedSplines = !SplineECS::SplineService::IsInitialized();
        if (m_StartedSplines)
            SplineECS::SplineService::Initialize();
        m_StartedMarkup = !MarkupECS::MarkupService::IsInitialized();
        if (m_StartedMarkup)
            MarkupECS::MarkupService::Initialize();
    }

    void TearDown() override
    {
        if (m_StartedMarkup)
            MarkupECS::MarkupService::Shutdown();
        if (m_StartedSplines)
            SplineECS::SplineService::Shutdown();
    }

    Scene::SceneDegradation Load(ECS::World& world, const std::string& objects)
    {
        const std::filesystem::path file = m_Directory.Path() / "loaded.scene";
        std::ofstream(file, std::ios::binary) << "[scene name=\"Refused\" version=1]\n" << objects;
        Scene::SceneInstantiateResult loaded = Scene::ReadSceneInto(world, file, {});
        EXPECT_TRUE(loaded);
        return std::move(loaded.Degradation);
    }

    // The lines of each object that a save writes, by the object's id.
    std::map<std::string, std::set<std::string>> Save(ECS::World& world)
    {
        const std::filesystem::path file = m_Directory.Path() / "saved.scene";
        EXPECT_TRUE(Scene::WriteSceneFile(world, file, {}));
        std::map<std::string, std::set<std::string>> objects;
        std::set<std::string>* object = nullptr;
        std::ifstream in(file, std::ios::binary);
        constexpr std::string_view kHeader = "[entity id=\"";
        for (std::string line; std::getline(in, line);)
        {
            if (line.starts_with(kHeader))
                object = &objects[line.substr(kHeader.size(), line.find('"', kHeader.size()) - kHeader.size())];
            else if (object)
                object->insert(line);
        }
        return objects;
    }

    // Loads one object for each row of `refused` and saves. Each refused line is in the saved file, or the load report
    // says that it is lost and the save writes nothing for its field. The same is true for each good line, but a line
    // with the default value has no row: a save can leave it out, and the object loses nothing.
    void ExpectEachLineKeptOrReported(const std::vector<RefusedLine>& refused, bool withGoodLines)
    {
        std::string text;
        for (std::size_t index = 0; index < refused.size(); ++index)
        {
            text += "\n[entity id=\"object" + std::to_string(index) + "x\"]\n";
            text += refused[index].Field + " = " + std::string(kUnreadable) + "\n";
            for (const std::string& line : refused[index].GoodLines)
                text += withGoodLines ? line + "\n" : std::string();
        }
        ECS::World world;
        const Scene::SceneDegradation report = Load(world, text);
        std::map<std::string, const Scene::SceneDegradation::Skip*> rows;
        for (const Scene::SceneDegradation::Skip& row : report.skips)
            rows[row.entityId + "/" + row.component + "." + row.field] = &row;
        std::map<std::string, std::set<std::string>> saved = Save(world);

        for (std::size_t index = 0; index < refused.size(); ++index)
        {
            const std::string& field = refused[index].Field;
            const std::string id = "object" + std::to_string(index) + "x";
            const auto row = rows.find(id + "/" + field);
            EXPECT_EQ(row == rows.end(), kFieldsThatTakeAnyText.contains(field))
                << field << ": a field that takes any text is in kFieldsThatTakeAnyText, and no other field";
            if (row == rows.end() || field == kOrderThatASaveWrites)
                continue;
            const std::set<std::string>& lines = saved[id];
            for (const std::string& good : withGoodLines ? refused[index].GoodLines : std::vector<std::string>{})
            {
                const auto goodRow = rows.find(id + "/" + FieldOf(good));
                if (goodRow != rows.end() && goodRow->second->preserved)
                {
                    // The reader needs the refused line for this one: the plan of a group needs its count of cells.
                    EXPECT_TRUE(lines.contains(good)) << field << " is refused, and " << good << " with it";
                    continue;
                }
                const bool written = std::ranges::any_of(lines, [&](const std::string& line)
                                                         { return FieldOf(line) == FieldOf(good); });
                const bool changed = refused[index].ChangedFields.contains(FieldOf(good));
                EXPECT_EQ(goodRow != rows.end(), changed && !written)
                    << field << " is refused, and the save " << (written ? "writes '" : "leaves out '") << good << "'";
            }
            const bool kept = lines.contains(field + " = " + std::string(kUnreadable));
            EXPECT_EQ(row->second->preserved, kept) << field << ": what the load report says";
            if (kept)
                continue;
            EXPECT_TRUE(!refused[index].DefaultsWriteIt || field == kSwitchOfAnObject) << field << " is lost";
            EXPECT_TRUE(std::ranges::none_of(lines, [&](const std::string& line) { return FieldOf(line) == field; }))
                << field << " is lost, and the save writes a value in its place";
        }
    }
};

} // namespace

TEST_F(SceneRefusedLine, EachFieldThatASaveWritesKeepsItsLineBesideAGoodLine)
{
    const std::vector<RefusedLine> refused = OneRefusedLineForEachField();
    ASSERT_GT(refused.size(), 1000u) << "precondition: the schemas of the engine are registered";
    ExpectEachLineKeptOrReported(refused, /*withGoodLines=*/true);
}

TEST_F(SceneRefusedLine, EachFieldThatASaveWritesKeepsItsLineWhenItIsTheOnlyLine)
{
    ExpectEachLineKeptOrReported(OneRefusedLineForEachField(), /*withGoodLines=*/false);
}

// The property name under which the walk of asset references visits `asset`, or empty when it does not visit it.
static std::string PropertyThatNames(const ECS::World& world, ECS::EntityHandle entity,
                                     const Scene::ISceneComponentSchema& schema, const GUID& asset)
{
    std::string named;
    schema.EnumerateAssetReferences(world, entity,
                                    [&](const GUID& guid, AssetType, std::string_view, std::string_view property)
                                    {
                                        if (guid == asset)
                                            named = property;
                                    });
    return named;
}

// Each field that a save writes as a reference to an asset is in the walk of the asset references when it is set,
// and the value 0 under the name that the walk gives clears it. The list of missing assets reads only that walk, and
// its Remove writes that value.
TEST_F(SceneRefusedLine, EachFieldThatHoldsAnAssetIsInTheWalkOfReferencesAndZeroClearsIt)
{
    Scene::EnsureTerrainGrassSceneSchemasRegistered();
    const GUID asset(std::string("6b1f9a52-0c3d-4e8f-9a71-2d4c5e6f7a81"));
    const std::string guidText = asset.ToString();
    const std::vector<std::string> values = {"&{" + guidText + "}", "[path=\"\" guid=\"" + guidText + "\"]"};
    std::size_t fieldsThatHoldAnAsset = 0;
    for (const Scene::ISceneComponentSchema* schema : Scene::SceneSchemaRegistry::GetAllSorted())
    {
        ECS::World world;
        const ECS::EntityHandle entity = world.CreateEntity();
        std::string error;
        if (!schema->AddDefault(world, entity, &error))
            continue;
        // A terrain reads its height map only when its base is one: with another base the walk leaves it out.
        if (schema->GetComponentName() == "Terrain")
            ASSERT_TRUE(schema->ApplyProperty(world, entity, {}, "basesource", "1", &error)) << error;
        const ECS::ComponentTypeId type = schema->GetOwnedComponentType();
        std::vector<std::uint8_t> defaults;
        world.CaptureComponentBytes(entity, type, defaults);
        for (const std::string& line : LinesOf(world, entity, *schema, /*everyField=*/true))
        {
            for (const std::string& value : values)
            {
                if (!schema->ApplyProperty(world, entity, {}, PropertyOf(line), value, &error))
                    continue;
                const bool holds = std::ranges::any_of(
                    LinesOf(world, entity, *schema, /*everyField=*/false), [&](const std::string& saved)
                    { return FieldOf(saved) == FieldOf(line) && saved.find(guidText) != std::string::npos; });
                const std::string named = PropertyThatNames(world, entity, *schema, asset);
                error.clear();
                const bool cleared = holds && !named.empty() &&
                                     schema->ApplyProperty(world, entity, {}, named, "0", &error) &&
                                     PropertyThatNames(world, entity, *schema, asset).empty();
                world.ApplyComponentBytesImmediate(entity, type, defaults);
                if (!holds)
                    continue;
                ++fieldsThatHoldAnAsset;
                EXPECT_FALSE(named.empty()) << FieldOf(line) << " holds an asset, and the walk of references does not visit it";
                EXPECT_TRUE(named.empty() || cleared)
                    << FieldOf(line) << ": the value 0 under the name '" << named << "' does not clear it. " << error;
                break;
            }
        }
    }
    EXPECT_GT(fieldsThatHoldAnAsset, 5u) << "precondition: the schemas of the engine are registered";
}

// The component's bytes do not change when a store beside it takes a new value. The new value goes into the file; a
// write to another value of the same store keeps the refused line.
TEST_F(SceneRefusedLine, AWriteToAValueInAStoreReplacesItsLineAndNoOther)
{
    struct Case
    {
        std::string Token;
        std::string Refused;
        std::string RefusedValue;
        std::string OtherField;
        std::string OtherValue;
        std::string Written;
    };
    const Case cases[] = {
        {"Spline", "point0.position", "(1, oops, 3)", "point1.radius", "9", "(7, 8, 9)"},
        {"AiGroup", "plan", "[1, oops]", "records", "[(5, 6, 1, (1, 2, 3), 1, 0, 0, 1, 1)]", "[3, 4]"},
        {"Markup", "tag0", "no quotes", "description", "\"other\"", "\"new\""},
    };
    for (const Case& row : cases)
    {
        SCOPED_TRACE(row.Token);
        std::string text = "\n[entity id=\"holder\"]\n";
        for (const std::string& line : kStoredValues.at(row.Token))
            text += FieldOf(line) == row.Token + "." + row.Refused
                        ? FieldOf(line) + " = " + row.RefusedValue + "\n"
                        : line + "\n";
        ECS::World world;
        const Scene::SceneDegradation report = Load(world, text);
        ASSERT_EQ(report.skips.size(), 1u);
        const ECS::EntityHandle holder = report.skips[0].entityHandle;
        const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find(row.Token);
        const auto write = [&](const std::string& property, const std::string& value)
        {
            std::string error;
            EXPECT_TRUE(schema->ApplyProperty(world, holder, {}, ToLowerAscii(property), value, &error)) << error;
        };

        write(row.OtherField, row.OtherValue);
        const std::string refusedLine = row.Token + "." + row.Refused + " = " + row.RefusedValue;
        std::set<std::string> lines = Save(world)["holder"];
        EXPECT_TRUE(lines.contains(refusedLine)) << testing::PrintToString(lines);
        EXPECT_TRUE(lines.contains(row.Token + "." + row.OtherField + " = " + row.OtherValue))
            << testing::PrintToString(lines);

        write(row.Refused, row.Written);
        lines = Save(world)["holder"];
        EXPECT_FALSE(lines.contains(refusedLine)) << testing::PrintToString(lines);
        EXPECT_TRUE(lines.contains(row.Token + "." + row.Refused + " = " + row.Written))
            << testing::PrintToString(lines);
    }
}

// A save writes the exposure of a sky under its present name, so the line with the second name is not lost.
TEST_F(SceneRefusedLine, ASecondNameOfAFieldThatASaveWritesIsNotLost)
{
    ECS::World world;
    const Scene::SceneDegradation report = Load(world, "\n[entity id=\"sky\"]\nSkyEnvironment.AerosolPreset = none\n"
                                                       "SkyEnvironment.exposureEVMidday = 1.5\n");
    ASSERT_EQ(report.skips.size(), 1u);
    EXPECT_EQ(report.skips[0].field, "AerosolPreset");
    const std::set<std::string> lines = Save(world)["sky"];
    EXPECT_TRUE(lines.contains("SkyEnvironment.SkyExposureTrim = 1.5")) << testing::PrintToString(lines);
}

// A save writes the depth of the haze only for the custom preset, and each other preset sets the depth when it loads.
// So a refused preset takes the depth out of the file, and the report names it.
TEST_F(SceneRefusedLine, AHazeDepthBesideARefusedPresetIsReportedAsLost)
{
    ECS::World world;
    const Scene::SceneDegradation report = Load(world, "\n[entity id=\"sky\"]\nSkyEnvironment.AerosolPreset = none\n"
                                                       "SkyEnvironment.AerosolOpticalDepth = 1\n");
    const std::set<std::string> lines = Save(world)["sky"];
    ASSERT_FALSE(lines.contains("SkyEnvironment.AerosolOpticalDepth = 1")) << "precondition: the save leaves it out";
    ASSERT_EQ(report.skips.size(), 2u);
    EXPECT_EQ(report.skips[0].field, "AerosolPreset");
    EXPECT_TRUE(report.skips[0].preserved);
    EXPECT_EQ(report.skips[1].field, "AerosolOpticalDepth");
    EXPECT_FALSE(report.skips[1].preserved);
}

// The preset comes after the depth and replaces it. So the sky never had the depth of the line, and a save loses
// nothing.
TEST_F(SceneRefusedLine, AHazeDepthThatThePresetReplacedIsNotLost)
{
    ECS::World world;
    const Scene::SceneDegradation report =
        Load(world, "\n[entity id=\"sky\"]\nSkyEnvironment.AerosolOpticalDepth = 1\n"
                    "SkyEnvironment.AerosolPreset = Hazy\nSkyEnvironment.Latitude = north\n");
    ASSERT_EQ(report.skips.size(), 1u);
    EXPECT_EQ(report.skips[0].field, "Latitude");
    const std::set<std::string> lines = Save(world)["sky"];
    EXPECT_TRUE(lines.contains("SkyEnvironment.AerosolPreset = Hazy")) << testing::PrintToString(lines);
}

// The object gets its name from its scene id. The line stays until a person renames the object.
TEST_F(SceneRefusedLine, ANameWithoutQuotesIsKeptUntilTheObjectIsRenamed)
{
    ECS::World world;
    const Scene::SceneDegradation report = Load(world, "\n[entity id=\"wall\"]\nName.value = North Wall\n");
    ASSERT_EQ(report.skips.size(), 1u);
    EXPECT_TRUE(report.skips[0].preserved);
    const ECS::EntityHandle wall = report.skips[0].entityHandle;
    ASSERT_NE(world.GetComponent<Components::Name>(wall), nullptr);
    EXPECT_EQ(world.GetComponent<Components::Name>(wall)->View(), "wall");
    EXPECT_TRUE(Save(world)["wall"].contains("Name.value = North Wall"));

    world.AddComponentImmediate(wall, Components::MakeName("Gate"));
    const std::set<std::string> lines = Save(world)["wall"];
    EXPECT_TRUE(lines.contains("Name.value = \"Gate\"")) << testing::PrintToString(lines);
    EXPECT_FALSE(lines.contains("Name.value = North Wall"));
}

// The lines of two rules, the second with a noise condition.
const std::vector<std::string> kTwoSurfaceRules = {
    "TerrainSurfaceRulesEffect.ruleCount = 2",
    "TerrainSurfaceRulesEffect.rule0.material = 1",
    "TerrainSurfaceRulesEffect.rule0.strength = 0.5",
    "TerrainSurfaceRulesEffect.rule0.conditionCount = 1",
    "TerrainSurfaceRulesEffect.rule0.condition0.kind = 2",
    "TerrainSurfaceRulesEffect.rule0.condition0.min = 100",
    "TerrainSurfaceRulesEffect.rule1.material = 3",
    "TerrainSurfaceRulesEffect.rule1.conditionCount = 1",
    "TerrainSurfaceRulesEffect.rule1.condition0.kind = 4",
    "TerrainSurfaceRulesEffect.rule1.condition0.noiseFrequency = 0.25",
    "TerrainSurfaceRulesEffect.rule1.condition0.noiseSeed = 7",
};

// A refused count takes the rules or the conditions out of the file, and the report names each of their lines. Another
// refused line takes no line out.
TEST_F(SceneRefusedLine, ARefusedLineOfASurfaceRuleNamesEachLineThatASaveLeavesOut)
{
    const std::map<std::string, std::size_t> lostBesideACount = {
        {"TerrainSurfaceRulesEffect.ruleCount", kTwoSurfaceRules.size() - 1},
        {"TerrainSurfaceRulesEffect.rule0.conditionCount", 2},
        {"TerrainSurfaceRulesEffect.rule1.conditionCount", 3},
    };
    for (const std::string& refused : kTwoSurfaceRules)
    {
        SCOPED_TRACE(refused);
        const std::string bad = FieldOf(refused) + " = " + (refused.ends_with("kind = 4") ? "3" : "one");
        std::string text = "\n[entity id=\"rules\"]\n";
        for (const std::string& line : kTwoSurfaceRules)
            text += (line == refused ? bad : line) + "\n";
        ECS::World world;
        const Scene::SceneDegradation report = Load(world, text);
        const std::set<std::string> lines = Save(world)["rules"];
        std::set<std::string> lost;
        for (const Scene::SceneDegradation::Skip& row : report.skips)
            if (!row.preserved)
                lost.insert(row.component + "." + row.field);

        const auto count = lostBesideACount.find(FieldOf(refused));
        EXPECT_EQ(lost.size(), count == lostBesideACount.end() ? 0u : count->second);
        EXPECT_TRUE(lines.contains(bad)) << testing::PrintToString(lines);
        for (const std::string& line : kTwoSurfaceRules)
            EXPECT_TRUE(line == refused || lines.contains(line) != lost.contains(FieldOf(line))) << line;
    }
}

// The surface rules of the one entity of `world` that has them, as bytes: what the terrain draws.
static std::vector<std::uint8_t> SurfaceRuleBytes(ECS::World& world)
{
    std::vector<std::uint8_t> bytes;
    for (auto* archetype : world.GetAllArchetypes())
        for (const ECS::EntityHandle entity : archetype->CollectEntities())
            if (const auto* rules = world.GetComponent<Components::TerrainSurfaceRulesEffect>(entity))
            {
                const auto* first = reinterpret_cast<const std::uint8_t*>(rules->Rules);
                bytes.assign(first, first + rules->RuleCount * sizeof(Components::TerrainSurfaceRule));
            }
    return bytes;
}

// A file has rules with a condition each, and one line of a rule has a typing error. The terrain looks as it does
// without that line. A rule with no condition covers the terrain, and a new condition hides its rule.
TEST_F(SceneRefusedLine, ATypingErrorInASurfaceRuleChangesNoRule)
{
    struct Case
    {
        int Rules;
        std::string Line;
    };
    const Case cases[] = {
        {4, "rule2.strenght = 0.5"},         {4, "rule2.condition1.minn = 5"}, {4, "rule2.condition1.min = five"},
        {3, "rule3.strenght = 0.5"},         {3, "rule3.strength = half"},     {3, "rule3.condition0.minn = 5"},
        {3, "rule3.condition0.min = five"},
    };
    for (const Case& row : cases)
    {
        SCOPED_TRACE(row.Line + " beside " + std::to_string(row.Rules) + " rules");
        const std::string token = "TerrainSurfaceRulesEffect.";
        std::string text = "\n[entity id=\"rules\"]\n" + token + "ruleCount = " + std::to_string(row.Rules) + "\n";
        for (int rule = 0; rule < row.Rules; ++rule)
        {
            const std::string key = token + "rule" + std::to_string(rule) + ".";
            text += key + "material = " + std::to_string(rule) + "\n" + key + "conditionCount = 1\n" +
                    key + "condition0.kind = 2\n" + key + "condition0.min = " + std::to_string(rule * 100) + "\n";
        }
        ECS::World without;
        ASSERT_TRUE(Load(without, text).skips.empty());
        const std::vector<std::uint8_t> rules = SurfaceRuleBytes(without);
        ASSERT_EQ(rules.size(), static_cast<std::size_t>(row.Rules) * sizeof(Components::TerrainSurfaceRule));

        ECS::World with;
        const Scene::SceneDegradation report = Load(with, text + token + row.Line + "\n");
        ASSERT_EQ(report.skips.size(), 1u);
        EXPECT_EQ(report.skips[0].component + "." + report.skips[0].field, token + FieldOf(row.Line));
        EXPECT_FALSE(report.skips[0].preserved);
        EXPECT_EQ(SurfaceRuleBytes(with), rules);
        EXPECT_TRUE(Save(with)["rules"].contains(token + "ruleCount = " + std::to_string(row.Rules)));
    }
}

// Rule 1 has a kind that the load refuses, and rule 2 is a slope rule. A pick of the slope is in the file, and so is
// the kind of rule 2 when it takes the place of rule 1.
TEST_F(SceneRefusedLine, ARefusedRuleKindIsGoneAfterAPickOrWhenItsRuleIsRemoved)
{
    const std::string kind = "TerrainSurfaceRulesEffect.rule0.condition0.kind = ";
    for (const bool pick : {true, false})
    {
        SCOPED_TRACE(pick ? "a pick" : "a removed rule");
        ECS::World world;
        const Scene::SceneDegradation report =
            Load(world, "\n[entity id=\"rules\"]\n"
                        "TerrainSurfaceRulesEffect.ruleCount = 2\n"
                        "TerrainSurfaceRulesEffect.rule0.conditionCount = 1\n" + kind + "3\n"
                        "TerrainSurfaceRulesEffect.rule1.conditionCount = 1\n"
                        "TerrainSurfaceRulesEffect.rule1.condition0.kind = 0\n");
        ASSERT_EQ(report.skips.size(), 1u);
        EXPECT_TRUE(Save(world)["rules"].contains(kind + "3")) << "nobody changed the rule";

        const ECS::EntityHandle holder = report.skips[0].entityHandle;
        auto rules = *world.GetComponent<Components::TerrainSurfaceRulesEffect>(holder);
        if (pick)
        {
            // The Inspector does the same for a pick.
            rules.Rules[0].Conditions[0].Kind = Components::TerrainRuleConditionKind::SlopeDegrees;
            rules.Rules[0].Conditions[0].RefusedKind = 0;
        }
        else
        {
            rules.Rules[0] = rules.Rules[1];
            rules.RuleCount = 1;
        }
        world.AddComponentImmediate(holder, rules);
        const std::set<std::string> lines = Save(world)["rules"];
        EXPECT_TRUE(lines.contains(kind + "0")) << testing::PrintToString(lines);
        EXPECT_FALSE(lines.contains(kind + "3"));
    }
}

// A save writes the settings of a planet only for a sphere, and its sculpt for each terrain. When the domain is
// refused, the report names each setting, so the save asks. When the person sets the domain, the save writes them.
TEST_F(SceneRefusedLine, ARefusedDomainNamesEachLineOfThePlanetThatASaveLeavesOut)
{
    const std::vector<std::string> planet = {
        "Terrain.planetRadius = 5000",
        "Terrain.atmosphereMode = 1",
        "Terrain.atmosphereShare = 0.25",
    };
    const std::string sculpt = "Terrain.heightLayer = \"" + GUID::Generate().ToString() + "\"";
    std::string text = "\n[entity id=\"planet\"]\nTerrain.domain = sphere\n";
    for (const std::string& line : planet)
        text += line + "\n";
    text += sculpt + "\n";
    ECS::World world;
    const Scene::SceneDegradation report = Load(world, text);

    ASSERT_EQ(report.skips.size(), planet.size() + 1);
    EXPECT_EQ(report.skips[0].field, "domain");
    EXPECT_TRUE(report.skips[0].preserved);
    for (std::size_t index = 0; index < planet.size(); ++index)
    {
        const Scene::SceneDegradation::Skip& row = report.skips[index + 1];
        EXPECT_EQ(row.component + "." + row.field, FieldOf(planet[index]));
        EXPECT_FALSE(row.preserved);
        EXPECT_EQ(row.line, report.skips[0].line + static_cast<int>(index) + 1);
        EXPECT_NE(row.message.find("'Terrain.domain'"), std::string::npos) << row.message;
    }
    EXPECT_EQ(report.DescribeSave(),
              "Saving removes 3 of them from the scene file and writes 1 of them back unchanged.");
    EXPECT_TRUE(Save(world)["planet"].contains(sculpt));

    ECS::World plane;
    const std::string unknown = "Terrain.planetRadius = 5000\nTerrain.noSuchField = 1\n";
    EXPECT_EQ(Load(plane, "\n[entity id=\"plane\"]\n" + unknown).skips.size(), 1u)
        << "an unknown field takes no other line out of the file";

    const ECS::EntityHandle holder = report.skips[0].entityHandle;
    Components::Terrain terrain = *world.GetComponent<Components::Terrain>(holder);
    terrain.Domain = Components::TerrainDomain::Spherical;
    world.AddComponentImmediate(holder, terrain);
    const std::set<std::string> lines = Save(world)["planet"];
    for (const std::string& line : planet)
        EXPECT_TRUE(lines.contains(line)) << line << " in " << testing::PrintToString(lines);
    EXPECT_TRUE(lines.contains(sculpt)) << testing::PrintToString(lines);
}

namespace
{

struct GatedDepthProbe
{
    uint32 Mode = 0;
};

// A save writes the depth, a value in a store beside the component, only for mode 1. The line `oldMode` is refused for
// its key.
class GatedDepthProbeSchema final : public Scene::ISceneComponentSchema
{
public:
    std::string_view GetComponentName() const override { return "GatedDepthProbe"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override { return ECS::GetComponentTypeId<GatedDepthProbe>(); }
    bool LinesFollowComponentBytes() const override { return false; }
    bool KeepsValuesInStore() const override { return true; }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity, const Scene::SceneWriteContext&,
                   std::vector<std::string>& outLines) const override
    {
        const auto* probe = world.GetComponent<GatedDepthProbe>(entity);
        if (!probe)
            return;
        outLines.push_back("GatedDepthProbe.mode = " + std::to_string(probe->Mode));
        if (probe->Mode == 1)
            outLines.push_back("GatedDepthProbe.depth = " + std::to_string(m_Depth));
    }

    bool ApplyProperty(ECS::World& world, ECS::EntityHandle entity, const Scene::SceneReadContext&,
                       std::string_view property, std::string_view value, std::string* outError) const override
    {
        GatedDepthProbe probe;
        Scene::CopyStoredComponent(probe, world.GetComponent<GatedDepthProbe>(entity));
        if (property == "oldmode" || !Scene::ParseInteger(value, property == "mode" ? probe.Mode : m_Depth, outError))
            return false;
        world.AddComponentImmediate(entity, probe);
        return true;
    }

    std::vector<std::size_t> FindLinesRefusedByKey(std::span<const std::pair<std::string_view, std::string_view>> props,
                                                   std::string*) const override
    {
        const auto old = std::ranges::find(props, "oldmode", &std::pair<std::string_view, std::string_view>::first);
        return old == props.end() ? std::vector<std::size_t>{}
                                  : std::vector<std::size_t>{static_cast<std::size_t>(old - props.begin())};
    }

    bool AddDefault(ECS::World& world, ECS::EntityHandle entity, std::string*) const override
    {
        world.AddComponentImmediate(entity, GatedDepthProbe{});
        return true;
    }

private:
    mutable uint32 m_Depth = 0;
};

// The probe's schema, registered as a game module's for one test.
class GatedDepthProbeRegistration
{
public:
    GatedDepthProbeRegistration()
    {
        ECS::ComponentRegistry::RegisterComponent<GatedDepthProbe>(
            std::string(ECS::ComponentTypeName<GatedDepthProbe>()));
        ECS::SetActiveRegistrationModule(kModule, 1);
        Scene::SceneSchemaRegistry::Register(std::make_unique<GatedDepthProbeSchema>());
        ECS::ClearActiveRegistrationModule();
    }
    ~GatedDepthProbeRegistration() { Scene::SceneSchemaRegistry::PurgeModuleSchemas(kModule, 1); }
    GatedDepthProbeRegistration(const GatedDepthProbeRegistration&) = delete;
    GatedDepthProbeRegistration& operator=(const GatedDepthProbeRegistration&) = delete;

private:
    static constexpr std::string_view kModule = "SceneRefusedLineTests";
};

// Refuses each block and names a line far behind its end, as a wrong schema of a game can.
class WrongIndexSchema final : public Scene::ISceneComponentSchema
{
public:
    std::string_view GetComponentName() const override { return "WrongIndexProbe"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override { return ECS::GetComponentTypeId<GatedDepthProbe>(); }
    void Serialize(const ECS::World&, ECS::EntityHandle, const Scene::SceneWriteContext&,
                   std::vector<std::string>&) const override
    {
    }
    bool ApplyProperty(ECS::World&, ECS::EntityHandle, const Scene::SceneReadContext&, std::string_view,
                       std::string_view, std::string*) const override
    {
        return false;
    }
    bool ApplyProperties(ECS::World&, ECS::EntityHandle, const Scene::SceneReadContext&,
                         std::span<const std::pair<std::string_view, std::string_view>>, std::string*,
                         std::size_t* outFailedIndex) const override
    {
        *outFailedIndex = 99;
        return false;
    }
    bool AddDefault(ECS::World&, ECS::EntityHandle, std::string*) const override { return false; }
};

} // namespace

TEST(SceneRefusedLineIndex, ASchemaThatNamesALineOutsideTheBlockLosesOneLineAtATime)
{
    ECS::World world;
    const std::pair<std::string_view, std::string_view> lines[] = {{"a", "1"}, {"b", "2"}};
    const std::vector<Scene::RefusedLine> refused =
        Scene::ApplyAcceptedLines(WrongIndexSchema{}, world, world.CreateEntity(), Scene::SceneReadContext{}, lines);
    ASSERT_EQ(refused.size(), 2u);
    EXPECT_EQ(refused[0].Index, 0u);
    EXPECT_EQ(refused[1].Index, 1u);
}

// The bytes of the component do not show that the depth is lost, and a line can be refused for its key alone.
TEST_F(SceneRefusedLine, ALostValueOfAStoreHasARowForEachWayToRefuseALine)
{
    const GatedDepthProbeRegistration registration;
    for (const std::string refused : {"mode = one", "oldMode = 1"})
    {
        SCOPED_TRACE(refused);
        ECS::World world;
        const Scene::SceneDegradation report =
            Load(world, "\n[entity id=\"probe\"]\nGatedDepthProbe." + refused + "\nGatedDepthProbe.depth = 5\n");
        ASSERT_EQ(report.skips.size(), 2u);
        EXPECT_EQ(report.skips[0].field, FieldOf(refused));
        EXPECT_EQ(report.skips[1].field, "depth");
        EXPECT_FALSE(report.skips[1].preserved);
        EXPECT_NE(report.skips[1].message.find("'GatedDepthProbe." + FieldOf(refused) + "'"), std::string::npos)
            << report.skips[1].message;
    }
}
