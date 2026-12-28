// The presets beside the generated project name the editor's own build tree, so Build in an IDE is the
// editor's build; the editor replaces the file only while it holds the bytes that the editor wrote.

#include "NativeScripting/CMakeInvoker.h"
#include "IdeWorkspaceFiles.h"
#include "NativeScripting/NativeBuildConfig.h"
#include "Types/PathUtils.h"
#include "../TestEnvVar.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ns = GameEngine::NativeScripting;
namespace fs = std::filesystem;

namespace
{
// An editor-shaped project module with the Ninja toolchain found.
ns::NativeBuildConfig MakeEditorConfig(const fs::path& root)
{
    ns::NativeBuildConfig config;
    config.SourceDir = root / "Assets";
    config.ProjectDir = root;
    config.BuildDir = root / ".Cache" / "NativeScripts" / "DebugFast" / "build";
    config.ActiveDir = root / ".Cache" / "NativeScripts" / "DebugFast" / "active";
    config.Config = "Release";
    config.SdkRoot = root / "Editor" / "SDK";
    config.NinjaExe = root / "Tools" / "ninja.exe";
    config.BuildLockTool = config.SdkRoot / "nativescripting" / "NativeBuildLock.exe";
    return config;
}

std::string ReadText(const fs::path& file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}
} // namespace

// The one configure preset is the editor's build: its tree, the Ninja generator, the build type of the
// editor's module build, the build lock tool as the make program, Ninja and the active folder for that
// tool, and the SDK. The build preset builds it.
TEST(IdeWorkspaceFiles, ThePresetNamesTheEditorsTreeGeneratorAndBuildType)
{
    const ns::NativeBuildConfig config = MakeEditorConfig("C:/Projects/MyGame");
    const nlohmann::json presets = nlohmann::json::parse(ns::IdeWorkspaceFiles::BuildPresetsContent(config));

    ASSERT_EQ(presets["configurePresets"].size(), 1u);
    const nlohmann::json& configure = presets["configurePresets"][0];
    EXPECT_EQ(configure["generator"], "Ninja");
    EXPECT_EQ(configure["binaryDir"], GameEngine::PathToUtf8(ns::CMakeInvoker::BuildTreeDir(config)));
    EXPECT_EQ(configure["binaryDir"], "C:/Projects/MyGame/.Cache/NativeScripts/DebugFast/build/ninja");
    const nlohmann::json& variables = configure["cacheVariables"];
    EXPECT_EQ(variables["CMAKE_BUILD_TYPE"], "Release");
    EXPECT_EQ(variables["CMAKE_MAKE_PROGRAM"], GameEngine::PathToUtf8(config.BuildLockTool));
    EXPECT_EQ(variables[ns::kNinjaCacheVariable], GameEngine::PathToUtf8(config.NinjaExe));
    EXPECT_EQ(variables[ns::kActiveDirCacheVariable], GameEngine::PathToUtf8(config.ActiveDir));
    EXPECT_EQ(variables["GAMEENGINE_SDK_DIR"], GameEngine::PathToUtf8(config.SdkRoot));

    ASSERT_EQ(presets["buildPresets"].size(), 1u);
    EXPECT_EQ(presets["buildPresets"][0]["configurePreset"], configure["name"]);
}

// A presets file without the editor's marker is a user's: it is never replaced, and the result names the
// file and the fix. A file with the marker is replaced, and a record that a cut write left behind follows it.
TEST(IdeWorkspaceFiles, APresetsFileWithoutTheEditorsMarkerIsNeverReplaced)
{
    const fs::path root = fs::temp_directory_path() / "ge_ide_presets_marker";
    std::error_code ec;
    fs::remove_all(root, ec);
    ns::NativeBuildConfig config = MakeEditorConfig(root);
    const fs::path presetsFile = root / "CMakeUserPresets.json";
    const fs::path record = root / ".Cache" / "NativeScripts" / "CMakeUserPresets.json.written";
    fs::create_directories(root, ec);
    // No marker; the marker's entry outside the `vendor` object; a file that is not JSON.
    const std::string markerEntry = "\"openengine.dev/editor\": { \"generatedBy\": \"The editor writes this file. A "
                                    "file without this entry is never replaced.\" }";
    for (const std::string& usersFile : {std::string("{ \"version\": 3, \"configurePresets\": [] }\n"),
                                         "{ \"version\": 3, " + markerEntry + " }\n",
                                         "{ \"vendor\": { " + markerEntry + " \n"})
    {
        std::ofstream(presetsFile, std::ios::binary | std::ios::trunc) << usersFile;
        std::string error;
        EXPECT_FALSE(ns::IdeWorkspaceFiles::WritePresets(config, error)) << usersFile;
        EXPECT_EQ(ReadText(presetsFile), usersFile) << "the editor replaced a file that a user wrote";
        EXPECT_NE(error.find(GameEngine::PathToUtf8(presetsFile)), std::string::npos) << error;
        EXPECT_NE(error.find("Move that file to another folder"), std::string::npos) << error;
    }

    fs::remove(presetsFile, ec);
    std::string error;
    ASSERT_TRUE(ns::IdeWorkspaceFiles::WritePresets(config, error)) << error;
    const std::string written = ReadText(presetsFile);
    EXPECT_NE(written.find("\"vendor\""), std::string::npos) << written;
    config.Config = "Debug";
    ASSERT_TRUE(ns::IdeWorkspaceFiles::WritePresets(config, error)) << error;
    EXPECT_NE(ReadText(presetsFile), written) << "the editor did not replace the file that carries its marker";

    fs::remove(record, ec);
    ASSERT_TRUE(ns::IdeWorkspaceFiles::WritePresets(config, error)) << error;
    EXPECT_FALSE(ReadText(record).empty()) << "the record did not follow a file that equals the new text";
    fs::remove_all(root, ec);
}

// A presets file that someone edited, with the marker kept, is not the editor's to replace: the editor keeps
// it until it is deleted, and then writes its own again.
TEST(IdeWorkspaceFiles, AnEditedPresetsFileIsNotOverwritten)
{
    const fs::path root = fs::temp_directory_path() / "ge_ide_presets_edited";
    std::error_code ec;
    fs::remove_all(root, ec);
    ns::NativeBuildConfig config = MakeEditorConfig(root);
    const fs::path presetsFile = root / "CMakeUserPresets.json";

    std::string error;
    ASSERT_TRUE(ns::IdeWorkspaceFiles::WritePresets(config, error)) << error;
    const std::string written = ReadText(presetsFile);
    ASSERT_FALSE(written.empty());

    config.Config = "Debug";
    ASSERT_TRUE(ns::IdeWorkspaceFiles::WritePresets(config, error)) << error;
    EXPECT_NE(ReadText(presetsFile), written) << "the editor did not replace the file that it wrote";

    const std::string edited = ReadText(presetsFile) + "\n";
    std::ofstream(presetsFile, std::ios::binary | std::ios::trunc) << edited;
    config.Config = "Release";
    ASSERT_TRUE(ns::IdeWorkspaceFiles::WritePresets(config, error)) << error;
    EXPECT_EQ(ReadText(presetsFile), edited) << "the editor replaced a file that someone edited";

    fs::remove(presetsFile, ec);
    ASSERT_TRUE(ns::IdeWorkspaceFiles::WritePresets(config, error)) << error;
    EXPECT_EQ(ReadText(presetsFile), written);
    fs::remove_all(root, ec);
}

// The writes of the presets file and of its record remove the stale temporary sibling of their own name,
// and keep the stale sibling of a longer name that only ends in that name: it belongs to another file.
TEST(IdeWorkspaceFiles, TheWritesRemoveOnlyTheStaleTemporarySiblingsOfTheirOwnFiles)
{
    const fs::path root = fs::temp_directory_path() / "ge_ide_presets_siblings";
    std::error_code ec;
    fs::remove_all(root, ec);
    const ns::NativeBuildConfig config = MakeEditorConfig(root);
    const fs::path recordDir = root / ".Cache" / "NativeScripts";
    fs::create_directories(recordDir, ec);
    // A writer number that no running process has.
    const fs::path ownSiblings[] = {root / "CMakeUserPresets.json.ge-2147483600-77-0.tmp",
                                    recordDir / "CMakeUserPresets.json.written.ge-2147483600-77-0.tmp"};
    const fs::path longerSiblings[] = {root / "MyCMakeUserPresets.json.ge-2147483600-77-0.tmp",
                                       recordDir / "MyCMakeUserPresets.json.written.ge-2147483600-77-0.tmp"};
    for (const fs::path& sibling : ownSiblings)
        std::ofstream(sibling, std::ios::binary) << "x";
    for (const fs::path& sibling : longerSiblings)
        std::ofstream(sibling, std::ios::binary) << "x";

    std::string error;
    ASSERT_TRUE(ns::IdeWorkspaceFiles::WritePresets(config, error)) << error;
    for (const fs::path& sibling : ownSiblings)
        EXPECT_FALSE(fs::exists(sibling)) << "the stale sibling stayed: " << GameEngine::PathToUtf8(sibling);
    for (const fs::path& sibling : longerSiblings)
        EXPECT_TRUE(fs::exists(sibling)) << "the write removed the sibling of another file: "
                                         << GameEngine::PathToUtf8(sibling);
    fs::remove_all(root, ec);
}

// A value keeps every '=' after the name's; a line without '=' gives no edit, and a missing batch gives none.
TEST(IdeWorkspaceFiles, AnEnvBatchValueKeepsItsEqualsSigns)
{
    const fs::path batch = fs::temp_directory_path() / "ge_env_batch_equals.bat";
    std::ofstream(batch, std::ios::binary) << "@echo off\r\nset \"GE_NO_EQUALS\"\r\nset \"GE_TEST_EQUALS=a=b=c\"\r\n";
    const std::vector<GameEngine::Platform::EnvironmentEdit> edits = ns::ReadEnvBatchEdits(batch);
    fs::remove(batch);
    ASSERT_EQ(edits.size(), 1u);
    EXPECT_EQ(edits[0].Name, "GE_TEST_EQUALS");
    EXPECT_EQ(edits[0].Value, std::optional<std::string>("a=b=c"));
    EXPECT_TRUE(ns::ReadEnvBatchEdits(batch).empty());
}

namespace
{
// `text` (ASCII, with `\u` escapes in the u16 literal) as the UTF-16LE bytes that `cmd /U` prints.
std::string Utf16LeBytes(std::u16string_view text)
{
    std::string bytes;
    for (const char16_t unit : text)
    {
        bytes.push_back(static_cast<char>(unit & 0xFF));
        bytes.push_back(static_cast<char>(unit >> 8));
    }
    return bytes;
}

// The probe's output: its start line, then `environment` as `set` prints it under `cmd /U`.
std::string ProbeOutput(std::u16string_view environment)
{
    std::u16string text(ns::kProbeStartWord.begin(), ns::kProbeStartWord.end());
    text.append(u" \r\n").append(environment);
    return Utf16LeBytes(text);
}

// The edits of a batch whose only content is `text`.
std::vector<GameEngine::Platform::EnvironmentEdit> EditsOfBatch(const std::string& fileName, const std::string& text)
{
    const fs::path batch = fs::temp_directory_path() / fileName;
    std::ofstream(batch, std::ios::binary) << text;
    std::vector<GameEngine::Platform::EnvironmentEdit> edits = ns::ReadEnvBatchEdits(batch);
    fs::remove(batch);
    return edits;
}
} // namespace

// The probe's UTF-16LE output becomes UTF-8 batch lines: a letter outside ASCII, one outside the basic plane and a
// value with backslashes keep their characters, and CRLF line ends go.
TEST(IdeWorkspaceFiles, TheCompilerEnvironmentBatchIsUtf8OfTheProbesUtf16Output)
{
    const std::string probe = ProbeOutput(u"INCLUDE=C:\\Kits\\ucrt\r\nLIB=C:\\Lib\r\nTMP=C:\\Users\\J\u00FCrgen\\Temp\r\n"
                                           u"GE_NOTE=\U0001F600\r\n");
    std::string error;
    const std::optional<std::string> batch = ns::CompilerEnvironmentBatch(probe, error);
    ASSERT_TRUE(batch.has_value()) << error;
    EXPECT_EQ(*batch, "@echo off\nset \"INCLUDE=C:\\Kits\\ucrt\"\nset \"LIB=C:\\Lib\"\n"
                      "set \"TMP=C:\\Users\\J\xC3\xBCrgen\\Temp\"\nset \"GE_NOTE=\xF0\x9F\x98\x80\"\n");
}

// Bytes that are not UTF-16LE text give no batch and an error that names the cause.
TEST(IdeWorkspaceFiles, AProbeOutputThatIsNotUtf16GivesNoBatch)
{
    const std::string probe = ProbeOutput(u"INCLUDE=C:\\Kits\\ucrt\r\nLIB=C:\\Lib\r\n");
    std::string error;
    EXPECT_FALSE(ns::CompilerEnvironmentBatch(probe + "x", error).has_value());
    EXPECT_NE(error.find("odd count of bytes"), std::string::npos) << error;

    error.clear();
    EXPECT_FALSE(ns::CompilerEnvironmentBatch(probe + Utf16LeBytes(u"GE_HALF=\xD83D\r\n"), error).has_value());
    EXPECT_NE(error.find("half of a surrogate pair"), std::string::npos) << error;
}

namespace
{
constexpr std::u16string_view kEnvironment = u"INCLUDE=C:\\Kits\\ucrt\r\nLIB=C:\\Lib\r\n";
constexpr std::string_view kBatchOfEnvironment = "@echo off\nset \"INCLUDE=C:\\Kits\\ucrt\"\nset \"LIB=C:\\Lib\"\n";

// The batch of `probe`, or the error when it gives none.
std::string BatchOrError(const std::string& probe)
{
    std::string error;
    const std::optional<std::string> batch = ns::CompilerEnvironmentBatch(probe, error);
    return batch ? *batch : "no batch: " + error;
}
} // namespace

// A shell's start-up commands can print text in the console's code page before the probe's start line. An odd count
// of bytes in front does not shift the UTF-16LE text after it.
TEST(IdeWorkspaceFiles, AnOddCountOfCodePageBytesBeforeTheStartLineIsNotPartOfTheBatch)
{
    EXPECT_EQ(BatchOrError("Hallo\r\n" + ProbeOutput(kEnvironment)), kBatchOfEnvironment);
}

// An even count of code-page bytes in front ("Grüß" in code page 1252 pairs into half of a surrogate pair) is dropped.
TEST(IdeWorkspaceFiles, AnEvenCountOfCodePageBytesBeforeTheStartLineIsNotPartOfTheBatch)
{
    EXPECT_EQ(BatchOrError("Gr\xFC\xDF\r\n" + ProbeOutput(kEnvironment)), kBatchOfEnvironment);
}

// A UTF-16LE line in front that reads as a variable does not become a variable of the batch.
TEST(IdeWorkspaceFiles, AUtf16LineBeforeTheStartLineIsNotPartOfTheBatch)
{
    EXPECT_EQ(BatchOrError(Utf16LeBytes(u"GE_AUTORUN=on\r\n") + ProbeOutput(kEnvironment)), kBatchOfEnvironment);
}

// Output without the start line gives no batch and an error that names the cause.
TEST(IdeWorkspaceFiles, AProbeOutputWithoutTheStartLineGivesNoBatch)
{
    std::string error;
    EXPECT_FALSE(ns::CompilerEnvironmentBatch(Utf16LeBytes(kEnvironment), error).has_value());
    EXPECT_NE(error.find("no start line"), std::string::npos) << error;
}

// A batch value with a letter outside ASCII reaches the edit unchanged; the same value in this process's environment
// gives no edit.
TEST(IdeWorkspaceFiles, AnEnvBatchValueOutsideAsciiIsComparedAsUtf8)
{
    const std::string line = "set \"GE_TEST_UMLAUT=T\xC3\xBCr\"\r\n";
    const std::vector<GameEngine::Platform::EnvironmentEdit> edits = EditsOfBatch("ge_env_batch_umlaut.bat", line);
    ASSERT_EQ(edits.size(), 1u);
    EXPECT_EQ(edits[0].Value, std::optional<std::string>("T\xC3\xBCr"));

    const GameEngine::Testing::ScopedEnvVar inherited("GE_TEST_UMLAUT_INHERITED", "T\xC3\xBCr");
    EXPECT_TRUE(EditsOfBatch("ge_env_batch_inherited.bat", "set \"GE_TEST_UMLAUT_INHERITED=T\xC3\xBCr\"\r\n").empty());
}

// A batch that is not UTF-8 (a letter of code page 437) is not a compiler-environment batch: it gives no edit.
TEST(IdeWorkspaceFiles, AnEnvBatchThatIsNotUtf8GivesNoEdit)
{
    EXPECT_TRUE(EditsOfBatch("ge_env_batch_oem.bat", "set \"GE_TEST_OEM=T\x81r\"\r\n").empty());
}
