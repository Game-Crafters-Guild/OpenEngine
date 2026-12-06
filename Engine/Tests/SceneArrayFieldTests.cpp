// A C array of a scalar, vector or color kind in a scene file is one line, its elements in order in
// brackets, each in its kind's own form. A load reads the line only when it holds the declared number
// of elements; any other count is a line of the load report, and the field keeps its default.

#include <gtest/gtest.h>

#include "Components/MathReflectionTraits.h"
#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/Reflection.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "Mathematics/Vector3.h"
#include "Scene/ReflectionSceneSchema.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

using namespace GameEngine;

struct SceneArrayFieldProbe
{
    std::uint32_t Seed = 3;
    float Weights[4] = {};
    std::int32_t Lanes[3] = {};
    bool Flags[2] = {};
    Mathematics::Vector3 Points[2] = {};
    std::uint16_t Tail = 7;
};
GE_REFLECT(SceneArrayFieldProbe, Seed, Weights, Lanes, Flags, Points, Tail);

// A component whose every field is an array.
struct SceneArrayOnlyProbe
{
    float Gains[3] = {1.0f, 1.0f, 1.0f};
};
GE_REFLECT(SceneArrayOnlyProbe, Gains);

// A struct with no reflection: a field of it has no scene form.
struct SceneArrayOpaqueValue
{
    std::uint32_t A = 0;
};

struct SceneArrayOpaqueProbe
{
    std::uint32_t Count = 1;
    SceneArrayOpaqueValue Blob{};
};
GE_REFLECT(SceneArrayOpaqueProbe, Count, Blob);

// An element of a struct array that holds an array of its own.
struct SceneArrayFieldEntry
{
    std::uint32_t Id = 0;
    float Scale[2] = {};
};
GE_REFLECT(SceneArrayFieldEntry, Id, Scale);

struct SceneArrayFieldTable
{
    SceneArrayFieldEntry Entries[2];
};
GE_REFLECT(SceneArrayFieldTable, Entries);

namespace
{

// Registers one reflected probe type's field table and default bytes, and a scene schema for it
// when it is a component the scenes carry.
template <class T>
void RegisterProbe(const char* sceneName, bool addable)
{
    const auto type = ECS::GetComponentTypeId<T>();
    ECS::ComponentFieldRegistry::Register(type, ECS::Reflection<T>::Fields, ECS::ComponentTypeName<T>());
    const T defaults{};
    ECS::ComponentFactory::RegisterDefaultBytes(type, &defaults, sizeof(defaults), addable);
    if (sceneName)
        Scene::SceneSchemaRegistry::Register(std::make_unique<Scene::ReflectionSceneSchema>(type, sceneName));
}

// The registries are process-wide, so the probes join them once.
void EnsureProbesRegistered()
{
    static const bool registered = []
    {
        RegisterProbe<SceneArrayFieldProbe>("SceneArrayFieldProbe", true);
        RegisterProbe<SceneArrayOnlyProbe>("SceneArrayOnlyProbe", true);
        RegisterProbe<SceneArrayOpaqueProbe>("SceneArrayOpaqueProbe", true);
        RegisterProbe<SceneArrayFieldEntry>(nullptr, false);
        RegisterProbe<SceneArrayFieldTable>("SceneArrayFieldTable", true);
        return true;
    }();
    ASSERT_TRUE(registered);
}

class SceneArrayField : public testing::Test
{
  protected:
    std::filesystem::path directory;

    void SetUp() override
    {
        EnsureProbesRegistered();
        directory = std::filesystem::temp_directory_path() /
                    ("SceneArrayFieldTests_" +
                     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(directory);
    }

    void TearDown() override
    {
        std::error_code error;
        std::filesystem::remove_all(directory, error);
    }

    static std::string ReadText(const std::filesystem::path& path)
    {
        std::ifstream file(path);
        return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    }

    static std::string EntityBlock(const std::string& text)
    {
        const std::size_t at = text.find("[entity");
        return at == std::string::npos ? std::string() : text.substr(at);
    }

    static void WriteText(const std::filesystem::path& path, const std::string& text)
    {
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        file << text;
    }

    // Saves `component` alone on one entity and returns the file's text.
    template <class T>
    static std::string SaveAlone(const T& component, const std::filesystem::path& path)
    {
        ECS::World source;
        source.Create(component);
        EXPECT_TRUE(Scene::WriteSceneFile(source, path));
        return ReadText(path);
    }

    // The one T of `world`, and a failure when it holds none or more than one.
    template <class T>
    static T OnlyOne(ECS::World& world)
    {
        T result{};
        int count = 0;
        world.Query<ECS::Read<T>>().Each(
            [&](const T& value)
            {
                result = value;
                ++count;
            });
        EXPECT_EQ(count, 1);
        return result;
    }

    static void ReplaceLine(std::string& text, const std::string& line, const std::string& replacement)
    {
        const std::size_t at = text.find(line);
        ASSERT_NE(at, std::string::npos) << text;
        text.replace(at, line.size(), replacement);
    }
};

SceneArrayFieldProbe AuthoredProbe()
{
    SceneArrayFieldProbe probe{};
    probe.Seed = 9;
    probe.Weights[0] = 0.5f;
    probe.Weights[1] = 1.0f;
    probe.Weights[2] = 2.0f;
    probe.Weights[3] = -3.0f;
    probe.Lanes[0] = -4;
    probe.Lanes[2] = 12;
    probe.Flags[1] = true;
    probe.Points[0] = Mathematics::Vector3(1.0f, 2.0f, 3.0f);
    probe.Points[1] = Mathematics::Vector3(4.0f, 5.0f, 6.5f);
    probe.Tail = 21;
    return probe;
}

TEST_F(SceneArrayField, ArraysAreWrittenAsOneListAndReadBackByTheirDeclaredSize)
{
    const SceneArrayFieldProbe authored = AuthoredProbe();
    const auto path = directory / "arrays.scene";
    const std::string text = SaveAlone(authored, path);

    EXPECT_NE(text.find("SceneArrayFieldProbe.Weights = [0.5, 1, 2, -3]"), std::string::npos) << text;
    EXPECT_NE(text.find("SceneArrayFieldProbe.Lanes = [-4, 0, 12]"), std::string::npos) << text;
    EXPECT_NE(text.find("SceneArrayFieldProbe.Flags = [false, true]"), std::string::npos) << text;
    EXPECT_NE(text.find("SceneArrayFieldProbe.Points = [(1, 2, 3), (4, 5, 6.5)]"), std::string::npos) << text;

    for (int pass = 0; pass < 2; ++pass)
    {
        ECS::World loaded;
        const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(loaded, path);
        ASSERT_TRUE(readResult) << readResult.Error->message;
        EXPECT_TRUE(readResult.Degradation.skips.empty());
        const SceneArrayFieldProbe actual = OnlyOne<SceneArrayFieldProbe>(loaded);
        EXPECT_EQ(actual.Seed, authored.Seed);
        for (int i = 0; i < 4; ++i)
            EXPECT_EQ(actual.Weights[i], authored.Weights[i]) << "Weights " << i;
        for (int i = 0; i < 3; ++i)
            EXPECT_EQ(actual.Lanes[i], authored.Lanes[i]) << "Lanes " << i;
        for (int i = 0; i < 2; ++i)
        {
            EXPECT_EQ(actual.Flags[i], authored.Flags[i]) << "Flags " << i;
            EXPECT_EQ(actual.Points[i].x, authored.Points[i].x) << "Points " << i;
            EXPECT_EQ(actual.Points[i].y, authored.Points[i].y) << "Points " << i;
            EXPECT_EQ(actual.Points[i].z, authored.Points[i].z) << "Points " << i;
        }
        EXPECT_EQ(actual.Tail, authored.Tail);
        ASSERT_TRUE(Scene::WriteSceneFile(loaded, path));
        EXPECT_EQ(EntityBlock(ReadText(path)), EntityBlock(text)) << "a resave changed the entity";
    }
}

TEST_F(SceneArrayField, AComponentThatHoldsOnlyArraysStaysOnItsEntity)
{
    SceneArrayOnlyProbe authored{};
    authored.Gains[0] = 0.25f;
    authored.Gains[1] = 2.0f;
    authored.Gains[2] = 4.0f;
    const auto path = directory / "only_arrays.scene";
    const std::string text = SaveAlone(authored, path);
    EXPECT_NE(text.find("SceneArrayOnlyProbe.Gains = [0.25, 2, 4]"), std::string::npos) << text;

    ECS::World loaded;
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(loaded, path);
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const SceneArrayOnlyProbe actual = OnlyOne<SceneArrayOnlyProbe>(loaded);
    EXPECT_EQ(actual.Gains[0], 0.25f);
    EXPECT_EQ(actual.Gains[1], 2.0f);
    EXPECT_EQ(actual.Gains[2], 4.0f);
}

// A list with fewer or more elements than the field holds is refused: the load report names the
// line and the count, the field keeps its default, nothing past the field changes, and a save
// writes the authored line back as it was.
TEST_F(SceneArrayField, AListWhoseCountDiffersFromTheDeclaredSizeIsALineOfTheLoadReport)
{
    const auto path = directory / "counts.scene";
    std::string text = SaveAlone(AuthoredProbe(), path);
    const std::string shortLine = "SceneArrayFieldProbe.Weights = [1, 2, 3]";
    const std::string longLine = "SceneArrayFieldProbe.Lanes = [1, 2, 3, 4, 5]";
    ReplaceLine(text, "SceneArrayFieldProbe.Weights = [0.5, 1, 2, -3]", shortLine);
    ReplaceLine(text, "SceneArrayFieldProbe.Lanes = [-4, 0, 12]", longLine);
    WriteText(path, text);

    ECS::World loaded;
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(loaded, path);
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const Scene::SceneDegradation& degradation = readResult.Degradation;
    ASSERT_EQ(degradation.skips.size(), 2u);
    for (const Scene::SceneDegradation::Skip& skip : degradation.skips)
    {
        EXPECT_EQ(skip.component, "SceneArrayFieldProbe");
        EXPECT_TRUE(skip.preserved) << skip.field << ": the authored line is not kept for the save";
        if (skip.field == "Weights")
            EXPECT_NE(skip.message.find("3 values, and the field holds 4"), std::string::npos) << skip.message;
        else
            EXPECT_NE(skip.message.find("5 values, and the field holds 3"), std::string::npos) << skip.message;
    }

    const SceneArrayFieldProbe actual = OnlyOne<SceneArrayFieldProbe>(loaded);
    for (int i = 0; i < 4; ++i)
        EXPECT_EQ(actual.Weights[i], 0.0f) << "Weights " << i;
    for (int i = 0; i < 3; ++i)
        EXPECT_EQ(actual.Lanes[i], 0) << "Lanes " << i;
    EXPECT_EQ(actual.Flags[1], true) << "the field after the long list changed";
    EXPECT_EQ(actual.Tail, 21);

    ASSERT_TRUE(Scene::WriteSceneFile(loaded, path));
    const std::string resaved = ReadText(path);
    EXPECT_NE(resaved.find(shortLine), std::string::npos) << resaved;
    EXPECT_NE(resaved.find(longLine), std::string::npos) << resaved;
}

// A list of the declared count with one element that does not read as its type is refused as a
// whole: the load report names the element's position, and the line is kept for the save.
TEST_F(SceneArrayField, AListWithAnElementThatDoesNotReadIsALineOfTheLoadReport)
{
    const auto path = directory / "element.scene";
    std::string text = SaveAlone(AuthoredProbe(), path);
    const std::string badLine = "SceneArrayFieldProbe.Weights = [0.5, 1, true, -3]";
    ReplaceLine(text, "SceneArrayFieldProbe.Weights = [0.5, 1, 2, -3]", badLine);
    WriteText(path, text);

    ECS::World loaded;
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(loaded, path);
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const Scene::SceneDegradation& degradation = readResult.Degradation;
    ASSERT_EQ(degradation.skips.size(), 1u);
    const Scene::SceneDegradation::Skip& skip = degradation.skips[0];
    EXPECT_EQ(skip.component, "SceneArrayFieldProbe");
    EXPECT_EQ(skip.field, "Weights");
    EXPECT_TRUE(skip.preserved) << "the authored line is not kept for the save";
    EXPECT_NE(skip.message.find("value 3 of the list"), std::string::npos) << skip.message;

    const SceneArrayFieldProbe actual = OnlyOne<SceneArrayFieldProbe>(loaded);
    for (int i = 0; i < 4; ++i)
        EXPECT_EQ(actual.Weights[i], 0.0f) << "Weights " << i;
    EXPECT_EQ(actual.Lanes[0], -4) << "the field after the refused list changed";
    EXPECT_EQ(actual.Lanes[2], 12) << "the field after the refused list changed";

    ASSERT_TRUE(Scene::WriteSceneFile(loaded, path));
    const std::string resaved = ReadText(path);
    EXPECT_NE(resaved.find(badLine), std::string::npos) << resaved;
}

TEST_F(SceneArrayField, AFieldWithNoSceneFormIsReportedOnceByName)
{
    std::vector<std::string> logLines;
    TestLog::ScopedEngineLogCapture capture(&logLines, Logger::LogLevel::Warning);
    Logger::Log::Warning("SceneArrayField capture self test");
    Logger::Log::Flush();
    ASSERT_EQ(TestLog::CountLinesContaining(logLines, "SceneArrayField capture self test"), 1u)
        << "the capture is not receiving engine warnings";

    SceneArrayOpaqueProbe authored{};
    authored.Count = 5;
    const std::string first = SaveAlone(authored, directory / "opaque_1.scene");
    const std::string second = SaveAlone(authored, directory / "opaque_2.scene");
    Logger::Log::Flush();
    EXPECT_NE(first.find("SceneArrayOpaqueProbe.Count = 5"), std::string::npos) << first;
    EXPECT_EQ(TestLog::CountLinesContaining(logLines, "'SceneArrayOpaqueProbe.Blob'"), 1u)
        << "the field with no scene form is not reported once";
    EXPECT_EQ(TestLog::CountLinesContaining(logLines, "is not saved"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(logLines, "is a value of a type with no reflected fields"), 1u)
        << "the warning does not name the kind of the field in plain words";
}

// An array inside an element of a struct array takes the same list form under the element's key.
TEST_F(SceneArrayField, AnArrayInsideAStructArrayElementRoundTrips)
{
    SceneArrayFieldTable authored{};
    authored.Entries[1].Id = 4;
    authored.Entries[1].Scale[0] = 0.5f;
    authored.Entries[1].Scale[1] = 3.0f;
    const auto path = directory / "element_arrays.scene";
    const std::string text = SaveAlone(authored, path);
    EXPECT_NE(text.find("SceneArrayFieldTable.Entries1.Scale = [0.5, 3]"), std::string::npos) << text;
    EXPECT_EQ(text.find("Entries0."), std::string::npos) << "a default element wrote a line:\n" << text;

    ECS::World loaded;
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(loaded, path);
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_TRUE(readResult.Degradation.skips.empty());
    const SceneArrayFieldTable actual = OnlyOne<SceneArrayFieldTable>(loaded);
    EXPECT_EQ(actual.Entries[1].Id, 4u);
    EXPECT_EQ(actual.Entries[1].Scale[0], 0.5f);
    EXPECT_EQ(actual.Entries[1].Scale[1], 3.0f);
}

} // namespace
