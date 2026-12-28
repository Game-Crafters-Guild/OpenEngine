// A settings file that the editor cannot read: the stores go on with the settings from before the break, each change
// waits in memory, and the file gets the changes when a person has repaired it.

#include "Editor/Settings/SettingsFiles.h"
#include "Editor/Settings/SettingsStore.h"

#include "FileSystem/FileOpenRecorder.h"
#include "TestTempDir.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace fs = std::filesystem;
namespace SettingsFiles = GameEngine::Editor::SettingsFiles;
using GameEngine::Editor::SettingsStore;
using nlohmann::json;

namespace
{

// Version control left both sides of `msaa` and of `tags`. The first side is the one from before the merge.
constexpr const char* kConflicted =
    "{\n"
    "  \"schemaVersion\": 1,\n"
    "  \"rendering\": {\n"
    "<<<<<<< HEAD\n"
    "    \"msaa\": 2,\n"
    "=======\n"
    "    \"msaa\": 4,\n"
    ">>>>>>> theirs\n"
    "    \"lodBias\": 1.5\n"
    "  },\n"
    "<<<<<<< HEAD\n"
    "  \"tags\": [\"Boss\"]\n"
    "=======\n"
    "  \"tags\": [\"Boss\", \"Loot\"]\n"
    ">>>>>>> theirs\n"
    "}\n";
constexpr const char* kResolved = R"({
  "schemaVersion": 1,
  "rendering": { "msaa": 4, "lodBias": 1.5 },
  "tags": ["Boss", "Loot"]
})";
constexpr const char* kNotJson = "{\n  \"tags\": [\"Boss\"\n}\n";
constexpr fs::perms kWrite = fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write;

class SettingsFilesTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        SettingsFiles::ForgetBroken(); // of the tests before
        m_Dir = GameEngine::TestUtils::MakeUniqueTempDirectory("SettingsFilesTests");
        fs::create_directories(m_Dir);
        m_File = m_Dir / "ProjectSettings.json";
    }

    void TearDown() override
    {
        SettingsFiles::ForgetBroken();
        std::error_code error;
        fs::remove_all(m_Dir, error);
    }

    static void WriteText(const fs::path& file, const std::string& text)
    {
        std::ofstream(file, std::ios::binary | std::ios::trunc) << text;
    }
    static std::string ReadText(const fs::path& file)
    {
        std::ifstream in(file, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), {}};
    }
    json ReadFile() const { return json::parse(ReadText(m_File)); }

    json LoadSettings(bool isKnown = true) const
    {
        SettingsStore store(m_File);
        EXPECT_EQ(store.Load(), isKnown);
        return store.Json();
    }
    void Change(const std::string& key, const json& value) const
    {
        SettingsStore store(m_File);
        (void)store.Load();
        store.SetJson(key, value);
        EXPECT_TRUE(store.Save());
    }

    fs::path m_Dir;
    fs::path m_File;
};

TEST_F(SettingsFilesTests, AMergedFileShowsTheSettingsFromBeforeTheMerge)
{
    WriteText(m_File, kConflicted);

    std::string error;
    SettingsStore store(m_File);
    EXPECT_TRUE(store.Load(&error));
    EXPECT_EQ(store.Json()["rendering"], json({{"msaa", 2}, {"lodBias", 1.5}}));
    EXPECT_EQ(store.Json()["tags"], json::array({"Boss"}));
    EXPECT_NE(error.find("ProjectSettings.json, from line 4 on"), std::string::npos) << error;
}

// The file broke while the editor ran: what the editor holds in memory comes from the settings that it read last.
TEST_F(SettingsFilesTests, AFileThatBreaksKeepsTheSettingsThatWereReadLast)
{
    WriteText(m_File, R"({ "tags": ["Boss", "Red"] })");
    LoadSettings();
    for (const char* broken : {kConflicted, kNotJson})
    {
        WriteText(m_File, broken);
        EXPECT_EQ(LoadSettings()["tags"], json::array({"Boss", "Red"}));
        SettingsFiles::ForgetBroken();
    }
}

TEST_F(SettingsFilesTests, AChangeWaitsForTheRepair)
{
    WriteText(m_File, kConflicted);
    json rendering = LoadSettings()["rendering"];
    rendering["lodBias"] = 2.0;
    Change("rendering", rendering);
    Change("toolbar", true);
    EXPECT_EQ(ReadText(m_File), kConflicted);
    EXPECT_EQ(LoadSettings()["rendering"]["lodBias"], 2.0) << "each page shows the change that waits";

    std::vector<fs::path> repaired;
    const GameEngine::EventSubscription subscription =
        SettingsFiles::Repaired().Subscribe([&repaired](const fs::path& file)
                                            { repaired.push_back(file); });
    SettingsFiles::TryAgain();
    EXPECT_EQ(ReadText(m_File), kConflicted);
    EXPECT_TRUE(repaired.empty());

    WriteText(m_File, kResolved);
    EXPECT_TRUE(SettingsFiles::TryAgain().empty());
    EXPECT_EQ(ReadFile(), json::parse(R"({ "schemaVersion": 1, "rendering": { "msaa": 4, "lodBias": 2.0 },
                                           "tags": ["Boss", "Loot"], "toolbar": true })"));
    EXPECT_EQ(LoadSettings(), ReadFile());
    EXPECT_EQ(repaired, std::vector<fs::path>{m_File});
    EXPECT_TRUE(SettingsFiles::ListBroken().empty());
}

// The change started from ["Boss"]. The person who repaired the file gave the list another value, which stays.
TEST_F(SettingsFilesTests, AValueFromTheRepairIsNotReplacedByAChangeThatWaited)
{
    WriteText(m_File, kConflicted);
    LoadSettings();
    Change("tags", json::array({"Boss", "Red"}));
    WriteText(m_File, kResolved);

    const std::vector<std::string> notSaved = SettingsFiles::TryAgain();
    ASSERT_EQ(notSaved.size(), 1u);
    EXPECT_TRUE(notSaved[0].starts_with("ProjectSettings.json has a value of its own now for 'tags'.")) << notSaved[0];
    EXPECT_EQ(ReadText(m_File), kResolved);
    EXPECT_EQ(LoadSettings()["tags"], json::array({"Boss", "Loot"}));
}

// A page writes the default of a setting that it does not find. The file can have a value, so the default never
// replaces it.
TEST_F(SettingsFilesTests, AChangeWithoutKnownSettingsReplacesNoValueOfTheFile)
{
    WriteText(m_File, kNotJson);
    EXPECT_EQ(LoadSettings(/*isKnown=*/false), json({{"schemaVersion", 1}}));
    Change("tags", json::array());
    Change("rendering", {{"msaa", 8}, {"hdr", true}});
    EXPECT_EQ(ReadText(m_File), kNotJson);

    WriteText(m_File, kResolved);
    const std::vector<std::string> notSaved = SettingsFiles::TryAgain();
    ASSERT_EQ(notSaved.size(), 1u);
    EXPECT_TRUE(notSaved[0].starts_with("ProjectSettings.json has values of its own for 2 settings")) << notSaved[0];
    EXPECT_EQ(ReadFile(), json::parse(R"({ "schemaVersion": 1, "tags": ["Boss", "Loot"],
                                           "rendering": { "msaa": 4, "lodBias": 1.5, "hdr": true } })"));
}

// A version control that locks files leaves the corrected file read-only.
TEST_F(SettingsFilesTests, AChangeWaitsUntilTheRepairedFileCanBeWritten)
{
    WriteText(m_File, kConflicted);
    LoadSettings();
    Change("toolbar", true);
    WriteText(m_File, kResolved);
    fs::permissions(m_File, kWrite, fs::perm_options::remove);

    EXPECT_TRUE(SettingsFiles::TryAgain().empty());
    const std::vector<SettingsFiles::BrokenFile> broken = SettingsFiles::ListBroken();
    ASSERT_EQ(broken.size(), 1u);
    EXPECT_EQ(broken[0].Why, SettingsFiles::Fault::Unwritable);
    EXPECT_TRUE(broken[0].HasChanges);
    EXPECT_TRUE(SettingsFiles::Describe(broken[0]).starts_with("Make ProjectSettings.json and its folder writable"))
        << SettingsFiles::Describe(broken[0]);
    EXPECT_EQ(ReadText(m_File), kResolved);
    json expected = json::parse(kResolved);
    expected["toolbar"] = true;
    EXPECT_EQ(LoadSettings(), expected);
    GameEngine::FileOpenRecorder::Start();
    SettingsFiles::TryAgain();
    EXPECT_TRUE(GameEngine::FileOpenRecorder::Stop().empty()) << "a refused write can take a second";

    fs::permissions(m_File, kWrite, fs::perm_options::add);
    EXPECT_TRUE(SettingsFiles::TryAgain().empty());
    EXPECT_EQ(ReadFile(), expected);
    EXPECT_TRUE(SettingsFiles::ListBroken().empty());
}

// A program that saves in place cuts the file before it writes the new text.
TEST_F(SettingsFilesTests, AnEmptyFileIsNoRepair)
{
    WriteText(m_File, kConflicted);
    LoadSettings();
    Change("toolbar", true);
    WriteText(m_File, "");
    SettingsFiles::TryAgain();
    EXPECT_EQ(ReadText(m_File), "");
    EXPECT_EQ(SettingsFiles::ListBroken().size(), 1u);

    WriteText(m_File, kResolved);
    SettingsFiles::TryAgain();
    EXPECT_EQ(ReadFile()["toolbar"], true);
    EXPECT_EQ(ReadFile()["tags"], json::array({"Boss", "Loot"}));
}

// The physics page writes the whole gravity back when one other setting changes.
TEST_F(SettingsFilesTests, AListOfFloatsThatAPageWroteBackIsNoChange)
{
    WriteText(m_File, R"({ "physics": { "gravity": [0.0, -9.81, 0.0], "maxSubSteps": 4 } })");
    LoadSettings();
    WriteText(m_File, kNotJson);
    Change("physics", {{"gravity", {0.0, static_cast<double>(-9.81f), 0.0}}, {"maxSubSteps", 8}});
    WriteText(m_File, R"({ "physics": { "gravity": [0.0, -5.0, 0.0], "maxSubSteps": 4 } })");
    EXPECT_TRUE(SettingsFiles::TryAgain().empty());
    EXPECT_EQ(ReadFile()["physics"], json({{"gravity", {0.0, -5.0, 0.0}}, {"maxSubSteps", 8}}));
}

TEST_F(SettingsFilesTests, ABrokenFileIsReadAgainOnlyAfterAWrite)
{
    WriteText(m_File, kConflicted);
    LoadSettings();
    GameEngine::FileOpenRecorder::Start();
    SettingsFiles::TryAgain();
    EXPECT_TRUE(GameEngine::FileOpenRecorder::Stop().empty());

    WriteText(m_File, std::string(kConflicted) + "\n");
    GameEngine::FileOpenRecorder::Start();
    SettingsFiles::TryAgain();
    SettingsFiles::TryAgain();
    const std::vector<GameEngine::RecordedFileOpen> opens = GameEngine::FileOpenRecorder::Stop();
    ASSERT_EQ(opens.size(), 1u);
    EXPECT_EQ(opens[0].Opens, 1u);
}

TEST_F(SettingsFilesTests, AFileThatAPersonDeletedTakesOnlyTheChanges)
{
    WriteText(m_File, kConflicted);
    LoadSettings();
    Change("toolbar", true);
    fs::remove(m_File);
    SettingsFiles::TryAgain();
    EXPECT_EQ(ReadFile(), json({{"schemaVersion", 1}, {"toolbar", true}}));
}

TEST_F(SettingsFilesTests, DefaultSettingsKeepEachOldFile)
{
    for (const char* oldName : {"ProjectSettings (Recovered).json", "ProjectSettings (Recovered 2).json"})
    {
        WriteText(m_File, kConflicted);
        LoadSettings();
        Change("layout", oldName);
        fs::path oldFile;
        std::string error;
        ASSERT_TRUE(SettingsFiles::StartWithDefaults(m_File, oldFile, error)) << error;
        EXPECT_EQ(oldFile, m_Dir / oldName);
        EXPECT_EQ(ReadText(oldFile), kConflicted);
        EXPECT_EQ(ReadFile(), json({{"schemaVersion", 1}, {"layout", oldName}}));
        EXPECT_EQ(LoadSettings(), ReadFile());
    }
}

// The person clicked the button after the repair and before the editor saw it.
TEST_F(SettingsFilesTests, DefaultSettingsDoNotReplaceARepairedFile)
{
    WriteText(m_File, kConflicted);
    LoadSettings();
    Change("tags", json::array({"Boss", "Red"}));
    WriteText(m_File, kResolved);
    fs::path oldFile;
    std::string text;
    EXPECT_TRUE(SettingsFiles::StartWithDefaults(m_File, oldFile, text));
    EXPECT_TRUE(oldFile.empty());
    EXPECT_TRUE(text.starts_with("ProjectSettings.json has a value of its own now for 'tags'.")) << text;
    EXPECT_EQ(ReadText(m_File), kResolved);
}

TEST_F(SettingsFilesTests, TheTextNamesTheFileAndTheLine)
{
    WriteText(m_File, kConflicted);
    LoadSettings();
    std::vector<SettingsFiles::BrokenFile> broken = SettingsFiles::ListBroken();
    ASSERT_EQ(broken.size(), 1u);
    EXPECT_EQ(broken[0].File, m_File);
    EXPECT_FALSE(broken[0].HasChanges);
    EXPECT_TRUE(SettingsFiles::Describe(broken[0])
                    .starts_with("Delete the merge markers in ProjectSettings.json, from line 4 on"))
        << SettingsFiles::Describe(broken[0]);

    WriteText(m_File, std::string("// a comment is allowed\n") + kNotJson);
    SettingsFiles::TryAgain();
    Change("toolbar", true);
    broken = SettingsFiles::ListBroken();
    ASSERT_EQ(broken.size(), 1u);
    EXPECT_TRUE(broken[0].HasChanges);
    EXPECT_TRUE(SettingsFiles::Describe(broken[0]).starts_with("Correct ProjectSettings.json, line 4, column 1: "))
        << SettingsFiles::Describe(broken[0]);
}

// A folder with the name of the file stands for a file that another program holds.
TEST_F(SettingsFilesTests, AFileThatCannotBeReadIsReadAgain)
{
    fs::create_directories(m_File);
    LoadSettings(/*isKnown=*/false);
    SettingsStore store(m_File);
    store.SetBool("toolbar", true);
    EXPECT_FALSE(store.Save());
    EXPECT_TRUE(SettingsFiles::ListBroken().empty()) << "another program can hold a file for a moment";
    SettingsFiles::TryAgain();
    EXPECT_EQ(SettingsFiles::ListBroken().size(), 1u);

    int repaired = 0;
    const GameEngine::EventSubscription subscription =
        SettingsFiles::Repaired().Subscribe([&repaired](const fs::path&)
                                            { ++repaired; });
    fs::remove(m_File);
    WriteText(m_File, kResolved);
    EXPECT_EQ(LoadSettings(), json::parse(kResolved)) << "the next look counts, before the editor tries again";
    Change("toolbar", true);
    EXPECT_EQ(ReadText(m_File), kResolved) << "the change waits for the next try";
    SettingsFiles::TryAgain();
    EXPECT_EQ(ReadFile()["toolbar"], true);
    EXPECT_EQ(repaired, 1) << "who got no settings at first loads them now";
    EXPECT_TRUE(SettingsFiles::ListBroken().empty());
}

TEST_F(SettingsFilesTests, AChangeOfABrokenFileThatAnotherProgramHoldsWaits)
{
    WriteText(m_File, kConflicted);
    LoadSettings();
    fs::remove(m_File);
    fs::create_directories(m_File);
    Change("toolbar", true);
    fs::remove(m_File);
    WriteText(m_File, kResolved);
    SettingsFiles::TryAgain();
    EXPECT_EQ(ReadFile()["toolbar"], true);
}

// The page has only its own value of the group, because it could not read the others.
TEST_F(SettingsFilesTests, AGroupFromAFileThatCouldNotBeReadReplacesNothing)
{
    fs::create_directories(m_File);
    SettingsStore store(m_File);
    EXPECT_FALSE(store.Load());
    fs::remove(m_File);
    WriteText(m_File, kResolved);
    store.SetJson("rendering", {{"msaa", 8}});
    EXPECT_TRUE(store.Save());
    EXPECT_EQ(ReadText(m_File), kResolved);

    // The owner of a group loads the file for the other keys only, and then saves its defaults.
    EXPECT_TRUE(store.Load());
    store.SetJson("rendering", {{"msaa", 8}});
    EXPECT_TRUE(store.Save());
    const std::vector<std::string> notSaved = SettingsFiles::TryAgain(); // the owners load again
    ASSERT_EQ(notSaved.size(), 1u);
    EXPECT_TRUE(notSaved[0].starts_with("ProjectSettings.json has a value of its own now for 'rendering.msaa'."))
        << notSaved[0];
    EXPECT_EQ(ReadText(m_File), kResolved);

    json rendering = LoadSettings()["rendering"];
    rendering["msaa"] = 8;
    Change("rendering", rendering);
    EXPECT_EQ(ReadFile()["rendering"], json({{"msaa", 8}, {"lodBias", 1.5}}));
}

TEST_F(SettingsFilesTests, TheChangesCanGoIntoAFileOfTheirOwn)
{
    WriteText(m_File, kConflicted);
    LoadSettings();
    Change("toolbar", true);
    fs::path newFile;
    std::string error;
    ASSERT_TRUE(SettingsFiles::WriteChangesApart(m_File, newFile, error)) << error;
    EXPECT_EQ(newFile, m_Dir / "ProjectSettings (Recovered).json");
    EXPECT_EQ(json::parse(ReadText(newFile)), json({{"schemaVersion", 1}, {"toolbar", true}}));
    EXPECT_EQ(ReadText(m_File), kConflicted);
    EXPECT_FALSE(SettingsFiles::ListBroken().at(0).HasChanges);
}

} // namespace
