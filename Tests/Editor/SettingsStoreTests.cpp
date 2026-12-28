// SettingsStore concurrency/merge contract: a store whose Load failed or went
// stale must never wipe keys another process wrote (the multi-editor
// Preferences.json clobber). Save merges per top-level key under an
// inter-process lock. A file that does not parse is never written.

#include "Editor/Settings/SettingsFiles.h"
#include "Editor/Settings/SettingsStore.h"

#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "ScopedReadOnlyFile.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace fs = std::filesystem;
using GameEngine::Editor::SettingsStore;

namespace
{

class SettingsStoreTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Dir = GameEngine::TestUtils::MakeUniqueTempDirectory("GameEngineSettingsStoreTests");
        fs::create_directories(m_Dir);
        m_File = m_Dir / "Preferences.json";
    }

    void TearDown() override
    {
        GameEngine::Editor::SettingsFiles::ForgetBroken();
        std::error_code ec;
        fs::remove_all(m_Dir, ec);
    }

    void WriteFile(const std::string& contents)
    {
        std::ofstream out(m_File, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(out.is_open());
        out << contents;
    }

    nlohmann::json ReadFileJson()
    {
        std::ifstream in(m_File, std::ios::binary);
        EXPECT_TRUE(in.is_open());
        return nlohmann::json::parse(in);
    }

    std::string ReadFileRaw() const
    {
        std::ifstream in(m_File, std::ios::binary);
        EXPECT_TRUE(in.is_open());
        std::ostringstream buffer;
        buffer << in.rdbuf();
        return buffer.str();
    }

    static constexpr const char* kFullPrefs = R"({
        "schemaVersion": 1,
        "lastProjectPath": "/projects/old",
        "toolbarVisible": true,
        "treeViewSize": 240
    })";

    fs::path m_Dir;
    fs::path m_File;
};

// The observed incident: an editor whose Load saw no file (Windows
// remove-then-rename window, transient IO) saves one key and the full prefs
// written by another editor in the meantime must survive.
TEST_F(SettingsStoreTests, EmptyLoadThenSavePreservesKeysWrittenMeanwhile)
{
    SettingsStore store(m_File);
    ASSERT_TRUE(store.Load());
    EXPECT_FALSE(store.Contains("toolbarVisible"));

    WriteFile(kFullPrefs);

    store.SetString("lastProjectPath", "/projects/new");
    ASSERT_TRUE(store.Save());

    const nlohmann::json onDisk = ReadFileJson();
    EXPECT_EQ(onDisk.value("lastProjectPath", ""), "/projects/new");
    EXPECT_TRUE(onDisk.value("toolbarVisible", false));
    EXPECT_EQ(onDisk.value("treeViewSize", 0), 240);
}

// Failed (unparseable) Load followed by Save, with the file valid again by save time. The store never had the values of
// the file, so what it saves can be a default: the file keeps each value that it has.
TEST_F(SettingsStoreTests, FailedLoadThenSavePreservesRecoveredDiskKeys)
{
    WriteFile("{ this is not json");

    SettingsStore store(m_File);
    std::string err;
    ASSERT_FALSE(store.Load(&err));

    WriteFile(kFullPrefs);

    store.SetString("lastProjectPath", "/projects/new");
    store.SetInt64("paletteSize", 12);
    ASSERT_TRUE(store.Save());
    GameEngine::Editor::SettingsFiles::TryAgain();

    const nlohmann::json onDisk = ReadFileJson();
    EXPECT_EQ(onDisk.value("lastProjectPath", ""), "/projects/old");
    EXPECT_TRUE(onDisk.value("toolbarVisible", false));
    EXPECT_EQ(onDisk.value("treeViewSize", 0), 240);
    EXPECT_EQ(onDisk.value("paletteSize", 0), 12);
}

// A person repairs a file with merge markers or with a slip in it. An editor that writes over it, or moves it to
// another name, takes both sides of the merge out of use.
TEST_F(SettingsStoreTests, SaveNeverReplacesAFileThatDoesNotParse)
{
    const std::string conflicted = "{\n<<<<<<< HEAD\n  \"treeViewSize\": 240\n=======\n  \"treeViewSize\": 300\n"
                                   ">>>>>>> theirs\n}\n";
    for (const std::string& broken : {conflicted, std::string("{ this is not json")})
    {
        WriteFile(broken);
        SettingsStore store(m_File);
        (void)store.Load();
        store.SetBool("toolbarVisible", true);
        (void)store.Save();

        EXPECT_EQ(ReadFileRaw(), broken);
        for (const auto& entry : fs::directory_iterator(m_Dir))
            EXPECT_TRUE(entry.path() == m_File || entry.path().extension() == ".lock") << entry.path();
        GameEngine::Editor::SettingsFiles::ForgetBroken();
    }
}

// Two editors load, each changes a different key, both save: both changes and
// all untouched keys survive regardless of save order.
TEST_F(SettingsStoreTests, ConcurrentStoresMergePerKey)
{
    WriteFile(kFullPrefs);

    SettingsStore a(m_File);
    SettingsStore b(m_File);
    ASSERT_TRUE(a.Load());
    ASSERT_TRUE(b.Load());

    a.SetString("lastProjectPath", "/projects/from-a");
    ASSERT_TRUE(a.Save());

    b.SetInt64("treeViewSize", 300);
    ASSERT_TRUE(b.Save());

    const nlohmann::json onDisk = ReadFileJson();
    EXPECT_EQ(onDisk.value("lastProjectPath", ""), "/projects/from-a");
    EXPECT_EQ(onDisk.value("treeViewSize", 0), 300);
    EXPECT_TRUE(onDisk.value("toolbarVisible", false));

    // Save syncs the store with the merged on-disk state.
    std::string fromA;
    EXPECT_TRUE(b.TryGetString("lastProjectPath", fromA));
    EXPECT_EQ(fromA, "/projects/from-a");
}

// A key the caller explicitly removed after a successful Load is removed from
// disk; everything else survives.
TEST_F(SettingsStoreTests, RemoveDeletesOnlyThatKey)
{
    WriteFile(kFullPrefs);

    SettingsStore store(m_File);
    ASSERT_TRUE(store.Load());
    EXPECT_TRUE(store.Remove("toolbarVisible"));
    ASSERT_TRUE(store.Save());

    const nlohmann::json onDisk = ReadFileJson();
    EXPECT_FALSE(onDisk.contains("toolbarVisible"));
    EXPECT_EQ(onDisk.value("treeViewSize", 0), 240);
    EXPECT_EQ(onDisk.value("lastProjectPath", ""), "/projects/old");
}

#if !defined(_WIN32)
// An existing file that cannot be read back must not be overwritten; Save
// fails instead of clobbering. (Permission bits are not enforceable this way
// on Windows, so POSIX only.)
TEST_F(SettingsStoreTests, SaveRefusesWhenExistingFileUnreadable)
{
    WriteFile(kFullPrefs);

    SettingsStore store(m_File);
    ASSERT_TRUE(store.Load());
    store.SetString("lastProjectPath", "/projects/new");

    fs::permissions(m_File, fs::perms::none);
    std::string err;
    EXPECT_FALSE(store.Save(&err));
    EXPECT_FALSE(err.empty());

    fs::permissions(m_File, fs::perms::owner_read | fs::perms::owner_write);
    const nlohmann::json onDisk = ReadFileJson();
    EXPECT_EQ(onDisk.value("lastProjectPath", ""), "/projects/old");
}
#endif

#if !defined(__EMSCRIPTEN__)
// A read-only settings file must be kept on every platform, matching FileSystem::PublishFile.
TEST_F(SettingsStoreTests, SaveRefusesAndPreservesReadOnlyFile)
{
    WriteFile(kFullPrefs);

    SettingsStore store(m_File);
    ASSERT_TRUE(store.Load());
    store.SetString("lastProjectPath", "/projects/new");

    std::vector<std::string> warnings;
    std::string saveError;
    {
        const GameEngine::TestUtils::ScopedReadOnlyFile readOnlyGuard(m_File);
        GameEngine::TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        EXPECT_FALSE(store.Save(&saveError));
        Logger::Log::Flush();
    }

    EXPECT_FALSE(saveError.empty());
    EXPECT_EQ(ReadFileRaw(), kFullPrefs);
    for (const auto& entry : fs::directory_iterator(m_Dir))
        EXPECT_NE(entry.path().extension(), ".tmp") << "Leftover temporary file: " << entry.path();
    const std::string expectedPath = GameEngine::PathToUtf8(m_File);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(warnings, expectedPath), 1u)
        << "Expected one read-only warning naming the file";
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(warnings, "Make it writable"), 1u)
        << "Expected one read-only warning stating how to fix it";
}
#endif

// A save sweeps orphaned temporary siblings left behind by a stopped writer for this settings file,
// without removing temporary files belonging to other files in the same folder.
TEST_F(SettingsStoreTests, SaveRemovesOrphanedTemporaryFileFromStoppedProcess)
{
    WriteFile(kFullPrefs);

    // 2147483600 is not a running process id (same sentinel as FileSystemTests).
    const fs::path orphan = m_Dir / "Preferences.json.ge-2147483600-77-0.tmp";
    const fs::path otherTargetOrphan = m_Dir / "OtherSettings.json.ge-2147483600-77-0.tmp";
    {
        std::ofstream(orphan, std::ios::binary) << "interrupted";
        std::ofstream(otherTargetOrphan, std::ios::binary) << "other";
    }
    ASSERT_TRUE(fs::exists(orphan));
    ASSERT_TRUE(fs::exists(otherTargetOrphan));

    SettingsStore store(m_File);
    ASSERT_TRUE(store.Load());
    store.SetString("lastProjectPath", "/projects/new");
    ASSERT_TRUE(store.Save());

    EXPECT_FALSE(fs::exists(orphan)) << "Expected Save to sweep orphaned temporary file for this settings file";
    EXPECT_TRUE(fs::exists(otherTargetOrphan)) << "Save must not remove temporary files belonging to another file";
}

} // namespace
