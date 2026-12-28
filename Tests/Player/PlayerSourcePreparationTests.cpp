#include "Engine/Build/PlayerSourcePreparation.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>

namespace fs = std::filesystem;
using GameEngine::CollectCustomPlayerSources;
using GameEngine::PreparePlayerSources;

namespace
{
std::string Read(const fs::path& file)
{
    std::ifstream stream(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

void Write(const fs::path& file, const std::string& text)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary | std::ios::trunc) << text;
}

using Snapshot = std::map<std::string, std::pair<std::string, fs::file_time_type>>;
Snapshot Capture(const fs::path& root)
{
    Snapshot result;
    for (const auto& entry : fs::recursive_directory_iterator(root))
        if (entry.is_regular_file())
            result.emplace(entry.path().lexically_relative(root).generic_string(),
                           std::make_pair(Read(entry.path()), entry.last_write_time()));
    return result;
}

class PlayerSourcePreparation : public testing::Test
{
protected:
    fs::path Root, Assets, Templates, Generated;
    std::vector<fs::path> Sources;
    std::string Error;

    void SetUp() override
    {
        static std::atomic<unsigned> sequence = 0;
        Root = fs::temp_directory_path() / ("ge_player_sources_" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "_" +
            std::to_string(sequence++));
        ASSERT_TRUE(fs::create_directory(Root));
        Assets = Root / "Project/Assets";
        Templates = Root / "SDK/templates/Player";
        Generated = Root / "Project/.Build/Player/Source";
        Write(Assets / "Scripts/Native/Gameplay.cpp", "#error must only compile in the native module\n");
        Write(Templates / "DesktopSources.txt", "# Desktop only\nmain.cpp\nPlayerApplication.cpp\nPlayerApplication.h\n");
        Write(Templates / "main.cpp", "#include \"PlayerApplication.h\"\nint main() { return Run(); }\n");
        Write(Templates / "PlayerApplication.h", "int Run();\n");
        Write(Templates / "PlayerApplication.cpp", "int Run() { return 0; }\n");
        Write(Templates / "WebMain.cpp", "#error Web only\n");
        Write(Templates / "WebDistLoader.cpp", "#include <emscripten/wget.h>\n");
    }
    void TearDown() override
    {
        std::error_code ec;
        if (!Closed.empty())
            fs::permissions(Closed, fs::perms::owner_all, fs::perm_options::replace, ec);
        fs::remove_all(Root, ec);
    }
    std::vector<fs::path> Collect()
    {
        std::vector<fs::path> custom;
        std::string error;
        EXPECT_TRUE(CollectCustomPlayerSources(Assets, custom, error)) << error;
        EXPECT_TRUE(error.empty()) << error;
        return custom;
    }
    bool Prepare()
    {
        return PreparePlayerSources(Templates, Generated, Collect(), Sources, Error);
    }

    // A folder whose permission bits the test clears; TearDown restores them so the fixture can remove it.
    fs::path Closed;
};
}

TEST_F(PlayerSourcePreparation, FirstExportWritesOnlyGeneratedDesktopSources)
{
    const auto before = Capture(Assets);
    ASSERT_TRUE(Prepare()) << Error;
    ASSERT_EQ(Sources.size(), 3u);
    EXPECT_EQ(Sources[0], Generated / "main.cpp");
    EXPECT_EQ(Sources[1], Generated / "PlayerApplication.cpp");
    EXPECT_EQ(Sources[2], Generated / "PlayerApplication.h");
    EXPECT_FALSE(fs::exists(Assets / "Source"));
    EXPECT_FALSE(fs::exists(Generated / "WebDistLoader.cpp"));
    EXPECT_FALSE(fs::exists(Generated / "WebMain.cpp"));
    EXPECT_EQ(Capture(Assets), before);
    EXPECT_TRUE(Collect().empty());
}

TEST_F(PlayerSourcePreparation, RepeatedExportRefreshesChangedAndNewCompanionsWithoutAssetWrites)
{
    ASSERT_TRUE(Prepare()) << Error;
    const auto before = Capture(Assets);
    const auto unchangedTime = fs::last_write_time(Generated / "PlayerApplication.cpp");
    Write(Templates / "main.cpp", "#include \"NewCompanion.h\"\nint main() { return Value; }\n");
    Write(Templates / "NewCompanion.h", "constexpr int Value = 0;\n");
    Write(Templates / "DesktopSources.txt", "main.cpp\nPlayerApplication.cpp\nPlayerApplication.h\nNewCompanion.h\n");
    // A stale build artifact is not discovered back into either executable or module.
    Write(Generated / "WebDistLoader.cpp", "#error stale browser template\n");
    ASSERT_TRUE(Prepare()) << Error;
    ASSERT_EQ(Sources.size(), 4u);
    EXPECT_EQ(Read(Generated / "main.cpp"), Read(Templates / "main.cpp"));
    EXPECT_EQ(Read(Generated / "NewCompanion.h"), Read(Templates / "NewCompanion.h"));
    EXPECT_EQ(fs::last_write_time(Generated / "PlayerApplication.cpp"), unchangedTime);
    EXPECT_EQ(Capture(Assets), before);
    EXPECT_TRUE(Collect().empty());
}

TEST_F(PlayerSourcePreparation, CustomApplicationAndLegacyCopiesAreNeverRefreshed)
{
    Write(Assets / "Source/main.cpp", "// deliberately customized legacy entry point\n");
    Write(Assets / "Source/PlayerApplication.cpp", "// custom application\n");
    Write(Assets / "Source/PlayerHdrOptions.h", "// user-owned companion\n");
    Write(Assets / "Source/WebDistLoader.cpp", "// ambiguous old copy remains user-owned\n");
    const auto before = Capture(Assets);
    ASSERT_TRUE(Prepare()) << Error;
    EXPECT_EQ(Sources, Collect());
    EXPECT_FALSE(fs::exists(Generated));
    EXPECT_EQ(Capture(Assets), before);
    ASSERT_TRUE(Prepare()) << Error;
    EXPECT_EQ(Capture(Assets), before);
    EXPECT_FALSE(fs::exists(Assets / "Source/PlayerApplication.h"));
}

TEST_F(PlayerSourcePreparation, ExplicitCustomPathsOutsideAssetsRemainSupportedAndDeduplicated)
{
    const auto custom = Root / "MyApplication/main.cpp";
    Write(custom, "// independent application\n");
    ASSERT_TRUE(PreparePlayerSources(Root / "NoSDK", Generated,
        {custom, custom.parent_path() / "./main.cpp"}, Sources, Error)) << Error;
    ASSERT_EQ(Sources.size(), 1u);
    EXPECT_EQ(Sources.front(), custom);
    EXPECT_EQ(Read(custom), "// independent application\n");
    EXPECT_FALSE(fs::exists(Generated));
}

TEST_F(PlayerSourcePreparation, CustomHelpersAreAddedButGameplaySourcesStayInTheModule)
{
    Write(Assets / "Source/Helpers/Utility.cpp", "// executable helper\n");
    Write(Assets / "Source/Helpers/Utility.h", "// executable helper header\n");
    Write(Assets / "Source/notes.txt", "not a source\n");
    const auto before = Capture(Assets);
    const auto custom = Collect();
    ASSERT_EQ(custom.size(), 2u);
    ASSERT_TRUE(Prepare()) << Error;
    EXPECT_EQ(Sources.size(), 5u);
    EXPECT_EQ(Capture(Assets), before);
    for (const auto& source : Sources)
        EXPECT_NE(source.filename(), "Gameplay.cpp");
}

// The Build panel turns this error into its refusal of the build. A collector that skipped
// the entry would let a build ship the template's entry point in place of the project's own.
TEST_F(PlayerSourcePreparation, ASourceEntryThatCannotBeReadFailsWithAnErrorThatNamesThePath)
{
    Write(Assets / "Source/Open.cpp", "// readable helper\n");
    const fs::path link = Assets / "Source/Loop.cpp";
    std::error_code linkError;
    fs::create_symlink("Loop.cpp", link, linkError);
    if (linkError)
        GTEST_SKIP() << "this machine cannot make a symbolic link (" << linkError.message()
                     << "); on Windows that needs developer mode or the privilege to create symbolic links";
    std::error_code queryError;
    static_cast<void>(fs::is_regular_file(link, queryError));
    if (!queryError)
        GTEST_SKIP() << "a link that points at itself does not make the query fail on this platform";

    std::vector<fs::path> custom;
    EXPECT_FALSE(CollectCustomPlayerSources(Assets, custom, Error));
    EXPECT_TRUE(custom.empty());
    EXPECT_NE(Error.find(link.filename().string()), std::string::npos) << Error;

    // The preparation names the same entry and the reason, without the library's own prefix.
    EXPECT_FALSE(PreparePlayerSources(Templates, Generated, {link}, Sources, Error));
    EXPECT_NE(Error.find(link.filename().string()), std::string::npos) << Error;
    EXPECT_EQ(Error.find("filesystem error"), std::string::npos) << Error;
}

// A link to a missing file is not a regular file, so it is not a source and is no error.
TEST_F(PlayerSourcePreparation, ALinkToAMissingFileIsNotASource)
{
    Write(Assets / "Source/Open.cpp", "// readable helper\n");
    std::error_code linkError;
    fs::create_symlink("Missing.cpp", Assets / "Source/Gone.cpp", linkError);
    if (linkError)
        GTEST_SKIP() << "this machine cannot make a symbolic link (" << linkError.message()
                     << "); on Windows that needs developer mode or the privilege to create symbolic links";

    EXPECT_EQ(Collect(), std::vector<fs::path>{Assets / "Source/Open.cpp"});
}

// A folder the collector cannot search may hold the project's own entry point, so it is an error, not a skip.
TEST_F(PlayerSourcePreparation, AFolderThatCannotBeSearchedFailsWithAnErrorThatNamesTheFolder)
{
    Write(Assets / "Source/Open.cpp", "// readable helper\n");
    Write(Assets / "Source/Closed/main.cpp", "// custom entry point\n");
    Closed = Assets / "Source/Closed";
    fs::permissions(Closed, fs::perms::none, fs::perm_options::replace);
    std::error_code probeError;
    static_cast<void>(fs::directory_iterator(Closed, probeError));
    if (!probeError)
        GTEST_SKIP() << "a folder without permission bits still opens: the test runs as root, or the file system "
                        "(on Windows, NTFS) ignores the bits";

    std::vector<fs::path> custom;
    EXPECT_FALSE(CollectCustomPlayerSources(Assets, custom, Error));
    EXPECT_TRUE(custom.empty());
    EXPECT_NE(Error.find("Closed"), std::string::npos) << Error;
}

// A Source folder whose own query fails may hold the project's own entry point, so it is an error, not a missing folder.
TEST_F(PlayerSourcePreparation, ASourceFolderThatCannotBeQueriedFailsWithAnErrorThatNamesTheFolder)
{
    const fs::path source = Assets / "Source";
    std::error_code linkError;
    fs::create_symlink("Source", source, linkError);
    if (linkError)
        GTEST_SKIP() << "this machine cannot make a symbolic link (" << linkError.message()
                     << "); on Windows that needs developer mode or the privilege to create symbolic links";
    std::error_code queryError;
    static_cast<void>(fs::status(source, queryError));
    if (!queryError)
        GTEST_SKIP() << "a link that points at itself does not make the query fail on this platform";

    std::vector<fs::path> custom;
    EXPECT_FALSE(CollectCustomPlayerSources(Assets, custom, Error));
    EXPECT_TRUE(custom.empty());
    EXPECT_NE(Error.find(source.generic_string()), std::string::npos) << Error;
}

TEST_F(PlayerSourcePreparation, MissingManifestFailsBeforeWritingGeneratedSources)
{
    ASSERT_TRUE(fs::remove(Templates / "DesktopSources.txt"));
    EXPECT_FALSE(Prepare());
    EXPECT_NE(Error.find("matching Editor SDK"), std::string::npos);
    EXPECT_FALSE(fs::exists(Generated));
}

TEST_F(PlayerSourcePreparation, MissingCompanionFailsBeforeAnyCopy)
{
    Write(Templates / "DesktopSources.txt", "main.cpp\nMissing.h\n");
    EXPECT_FALSE(Prepare());
    EXPECT_NE(Error.find("Missing.h"), std::string::npos);
    EXPECT_FALSE(fs::exists(Generated));
}

TEST_F(PlayerSourcePreparation, UnsafeManifestEntriesAreRejectedBeforeAnyCopy)
{
    for (const char* entry : {"../escape.cpp", "/escape.cpp", "C:/escape.cpp",
                              "folder/../escape.cpp", "folder\\escape.cpp", "./main.cpp", "main.cpp;other.cpp"})
    {
        SCOPED_TRACE(entry);
        Write(Templates / "DesktopSources.txt", std::string("main.cpp\n") + entry + "\n");
        EXPECT_FALSE(Prepare());
        EXPECT_NE(Error.find("Invalid desktop Player source"), std::string::npos);
        EXPECT_FALSE(fs::exists(Generated));
    }
}

TEST_F(PlayerSourcePreparation, ManifestSupportsWhitespaceCommentsNestedFilesAndStableDeduplication)
{
    Write(Templates / "Companions/Options.h", "// nested companion\n");
    Write(Templates / "DesktopSources.txt", " \r\n # comment\r\n main.cpp \r\nmain.cpp\nCompanions/Options.h\n");
    ASSERT_TRUE(Prepare()) << Error;
    ASSERT_EQ(Sources.size(), 2u);
    EXPECT_EQ(Sources[0], Generated / "main.cpp");
    EXPECT_EQ(Sources[1], Generated / "Companions/Options.h");
}

TEST_F(PlayerSourcePreparation, EmptyManifestCannotProduceAnEmptyExecutable)
{
    Write(Templates / "DesktopSources.txt", "# no sources\n\n");
    EXPECT_FALSE(Prepare());
    EXPECT_NE(Error.find("nonempty"), std::string::npos);
    EXPECT_FALSE(fs::exists(Generated));
}

// A name in two scripts is outside every single code page. The dedupe keys and the texts are UTF-8, so the
// preparation keeps one copy of the source and throws nothing.
TEST_F(PlayerSourcePreparation, ASourceNameInTwoScriptsIsCollectedAndDeduplicated)
{
    const fs::path helper = Assets / "Source" / fs::path(u8"Größe_名前.cpp");
    Write(helper, "// helper whose name is in two scripts\n");
    ASSERT_EQ(Collect(), std::vector<fs::path>{helper});
    ASSERT_TRUE(PreparePlayerSources(Templates, Generated, {helper, helper.parent_path() / "." / helper.filename()},
                                     Sources, Error)) << Error;
    ASSERT_EQ(Sources.size(), 4u);
    EXPECT_EQ(Sources.front(), helper);
}
