#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "Engine/Build/CancellableShellProcess.h"
#include "Platform/Process.h"
#include "Rendering/Common/Utils.h"
#include "StagedTestPaths.h"
#include "TestTempDir.h"
#include "TestUtils.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine::Rendering;

#if RENDERING_ENABLE_SPIRV_REFLECTION

namespace
{

namespace fs = std::filesystem;

// Cyrillic, Greek and Hebrew letters: no single-byte Windows code page holds all three.
constexpr std::string_view kFolderOutsideTheCodePage =
    "\xD0\xBA\xD0\xB8\xD1\x80\xD0\xB8\xD0\xBB\xD0\xBB\xD0\xB8\xD1\x86\xD0\xB0_\xCE\xA9\xD7\x90";

// Locate the ShaderReflect CLI relative to THIS test binary, never the cwd:
// tests stage to bin/<config>/Tests/, tools to bin/<config>/Tools/.
fs::path ShaderReflectExecutablePath()
{
    return GameEngine::TestPaths::ExecutableDirectory().parent_path() / "Tools" / GE_SHADER_REFLECT_FILENAME;
}

bool ReadFileContents(const fs::path& path, std::string& out)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

bool WriteTextFile(const fs::path& path, std::string_view text)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out)
        return false;
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    return out.good();
}

bool HasChunkNamed(const nlohmann::json& listing, std::string_view name)
{
    if (!listing.is_array())
        return false;
    return std::any_of(listing.begin(), listing.end(),
                       [name](const nlohmann::json& entry)
                       { return entry.is_object() && entry.value("name", std::string()) == name; });
}

bool IsSingleErrorLine(std::string_view text)
{
    if (!text.empty() && text.back() == '\n')
        text.remove_suffix(1);
    if (!text.empty() && text.back() == '\r')
        text.remove_suffix(1);
    return !text.empty() && text.find('\n') == std::string_view::npos && text.find('\r') == std::string_view::npos;
}

bool IsStrictAsciiText(std::string_view text)
{
    return std::all_of(text.begin(), text.end(),
                       [](char ch)
                       {
                           const unsigned char byte = static_cast<unsigned char>(ch);
                           return byte == '\n' || byte == '\r' || (byte >= 0x20u && byte <= 0x7Eu);
                       });
}

bool HasExitCodeLine(std::string_view helpText, int code)
{
    const std::string prefix = std::to_string(code);
    std::size_t lineStart = 0;
    while (lineStart < helpText.size())
    {
        const std::size_t lineEnd = helpText.find('\n', lineStart);
        std::string_view line = lineEnd == std::string_view::npos
            ? helpText.substr(lineStart)
            : helpText.substr(lineStart, lineEnd - lineStart);
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
            line.remove_prefix(1);
        if (line.size() > prefix.size() && line.substr(0, prefix.size()) == prefix &&
            (line[prefix.size()] == ' ' || line[prefix.size()] == '\t'))
            return true;
        if (lineEnd == std::string_view::npos)
            break;
        lineStart = lineEnd + 1;
    }
    return false;
}

struct CapturedStreamsResult
{
    int ExitCode = GameEngine::ShellProcessResult::kNotStarted;
    std::string StdoutText;
    std::string StderrText;
};

CapturedStreamsResult RunProcessWithSeparateStreams(const std::string& executable,
                                                    const std::vector<std::string>& arguments)
{
    GameEngine::ProcessLaunch launch;
    launch.Executable = executable;
    launch.Arguments = arguments;
    launch.StderrJoinsStdout = false;

    CapturedStreamsResult captured;
    GameEngine::CancellableShellProcess process;
    const GameEngine::ShellProcessResult result = process.Run(
        launch,
        []() { return false; },
        [&captured](const std::string& line)
        {
            captured.StdoutText += line;
            captured.StdoutText.push_back('\n');
        });
    captured.ExitCode = result.exitCode;
    captured.StderrText = result.stderrTail;
    return captured;
}

void ExpectBadRecipeField(const std::string& exeUtf8,
                          const fs::path& recipePath,
                          const std::vector<std::string>& extraArgs,
                          std::string_view fieldName,
                          std::string_view actualType)
{
    const std::string pathUtf8 = GameEngine::PathToNativeUtf8(recipePath);
    std::vector<std::string> args = extraArgs;
    args.push_back("--recipe");
    args.push_back(pathUtf8);
    const CapturedStreamsResult run = RunProcessWithSeparateStreams(exeUtf8, args);
    EXPECT_EQ(run.ExitCode, 7) << "stdout:\n" << run.StdoutText << "\nstderr:\n" << run.StderrText;
    EXPECT_TRUE(run.StdoutText.empty()) << "expected empty stdout on wrong-type recipe; got:\n" << run.StdoutText;
    EXPECT_TRUE(IsSingleErrorLine(run.StderrText)) << run.StderrText;
    const std::size_t pathPos = run.StderrText.find(pathUtf8);
    EXPECT_NE(pathPos, std::string::npos) << run.StderrText;
    std::string messageWithoutPath = run.StderrText;
    if (pathPos != std::string::npos)
        messageWithoutPath.erase(pathPos, pathUtf8.size());
    EXPECT_TRUE(IsStrictAsciiText(messageWithoutPath)) << run.StderrText;
    EXPECT_NE(messageWithoutPath.find(fieldName), std::string::npos) << run.StderrText;
    EXPECT_NE(messageWithoutPath.find("string"), std::string::npos) << run.StderrText;
    EXPECT_NE(messageWithoutPath.find(actualType), std::string::npos) << run.StderrText;
    EXPECT_EQ(run.StderrText.find("No inputs provided"), std::string::npos) << run.StderrText;
}

} // namespace

#endif

TEST(ShaderReflectCLIValidation, FailsOnDescriptorConflict)
{
#if !RENDERING_ENABLE_SPIRV_REFLECTION
    GTEST_SKIP() << "Reflection disabled";
#else
    const fs::path exePath = ShaderReflectExecutablePath();
    ASSERT_TRUE(fs::exists(exePath)) << "ShaderReflect not staged relative to test binary: "
                                     << GameEngine::PathToUtf8(exePath);

    // Use conflict shaders (set0,binding0 UBO vs sampler)
    const fs::path vs = fs::absolute(Utils::ResolveShaderPath("conflict_vs.vert.spv"));
    const fs::path fs_ = fs::absolute(Utils::ResolveShaderPath("conflict_fs.frag.spv"));
    ASSERT_TRUE(fs::exists(vs)) << GameEngine::PathToUtf8(vs);
    ASSERT_TRUE(fs::exists(fs_)) << GameEngine::PathToUtf8(fs_);

    // A nonzero exit code alone does not prove that the tool ran: a failed start
    // is also nonzero. The tool's diagnostic in the captured output is the proof.
    const GameEngine::ShellProcessResult run = GameEngine::RunProcessCaptured(
        GameEngine::PathToUtf8(exePath),
        {"--vs", GameEngine::PathToUtf8(vs), "--fs", GameEngine::PathToUtf8(fs_), "--out", "conflict.shaderdesc"});
    EXPECT_NE(run.exitCode, 0) << "CLI should fail validation on conflicts; output:\n" << run.output;
    EXPECT_NE(run.output.find("DescriptorConflict"), std::string::npos)
        << "expected the tool's conflict diagnostic (proves it actually ran); got:\n"
        << run.output;
#endif
}

TEST(ShaderReflectCLIValidation, ReflectsAndPackagesUnderFolderOutsideTheCodePage)
{
#if !RENDERING_ENABLE_SPIRV_REFLECTION
    GTEST_SKIP() << "Reflection disabled";
#else
    const fs::path exePath = ShaderReflectExecutablePath();
    ASSERT_TRUE(fs::exists(exePath)) << "ShaderReflect not staged relative to test binary: "
                                     << GameEngine::PathToUtf8(exePath);

    fs::path sourceSpv;
    ASSERT_TRUE(GameEngine::Rendering::Tests::ResolveShaderPath("pc_compute.comp.spv", sourceSpv))
        << "pc_compute.comp.spv not found in CompileShaders output";

    const GameEngine::TestUtils::ScopedTempDir tempRoot(
        GameEngine::TestUtils::MakeUniqueTempDirectory("shader_reflect_utf8"));
    const fs::path asciiDir = tempRoot.Path() / "ascii";
    const fs::path unicodeDir = tempRoot.Path() / GameEngine::PathFromUtf8(kFolderOutsideTheCodePage);
    ASSERT_TRUE(fs::create_directories(asciiDir));
    ASSERT_TRUE(fs::create_directories(unicodeDir));

    const fs::path asciiSpv = asciiDir / "shader.comp.spv";
    const fs::path unicodeSpv = unicodeDir / "shader.comp.spv";
    fs::copy_file(sourceSpv, asciiSpv);
    fs::copy_file(sourceSpv, unicodeSpv);

    const std::string exeUtf8 = GameEngine::PathToUtf8(exePath);

    // JSON reflection output matches byte-for-byte between ASCII and non-code-page folders.
    const fs::path asciiJsonPath = asciiDir / "out.json";
    const fs::path unicodeJsonPath = unicodeDir / "out.json";
    const GameEngine::ShellProcessResult asciiJsonRun = GameEngine::RunProcessCaptured(
        exeUtf8, {"--cs", GameEngine::PathToUtf8(asciiSpv), "--out", GameEngine::PathToUtf8(asciiJsonPath)});
    ASSERT_EQ(asciiJsonRun.exitCode, 0) << asciiJsonRun.output;

    const GameEngine::ShellProcessResult unicodeJsonRun = GameEngine::RunProcessCaptured(
        exeUtf8, {"--cs", GameEngine::PathToUtf8(unicodeSpv), "--out", GameEngine::PathToUtf8(unicodeJsonPath)});
    ASSERT_EQ(unicodeJsonRun.exitCode, 0) << unicodeJsonRun.output;
    ASSERT_TRUE(fs::exists(unicodeJsonPath));

    std::string asciiJsonBytes;
    std::string unicodeJsonBytes;
    ASSERT_TRUE(ReadFileContents(asciiJsonPath, asciiJsonBytes));
    ASSERT_TRUE(ReadFileContents(unicodeJsonPath, unicodeJsonBytes));
    EXPECT_EQ(unicodeJsonBytes, asciiJsonBytes);

    const nlohmann::json parsedJson = nlohmann::json::parse(unicodeJsonBytes);
    ASSERT_TRUE(parsedJson.contains("pushConstants"));
    EXPECT_FALSE(parsedJson["pushConstants"].empty());

    // Binary .shaderpkg output matches byte-for-byte and round-trips through every package mode.
    const fs::path asciiPkgPath = asciiDir / "shader.shaderpkg";
    const fs::path unicodePkgPath = unicodeDir / "shader.shaderpkg";
    const GameEngine::ShellProcessResult asciiPkgRun = GameEngine::RunProcessCaptured(
        exeUtf8, {"--cs", GameEngine::PathToUtf8(asciiSpv), "--out", GameEngine::PathToUtf8(asciiPkgPath)});
    ASSERT_EQ(asciiPkgRun.exitCode, 0) << asciiPkgRun.output;

    const GameEngine::ShellProcessResult unicodePkgRun = GameEngine::RunProcessCaptured(
        exeUtf8, {"--cs", GameEngine::PathToUtf8(unicodeSpv), "--out", GameEngine::PathToUtf8(unicodePkgPath)});
    ASSERT_EQ(unicodePkgRun.exitCode, 0) << unicodePkgRun.output;
    ASSERT_TRUE(fs::exists(unicodePkgPath));

    std::string asciiPkgBytes;
    std::string unicodePkgBytes;
    ASSERT_TRUE(ReadFileContents(asciiPkgPath, asciiPkgBytes));
    ASSERT_TRUE(ReadFileContents(unicodePkgPath, unicodePkgBytes));
    EXPECT_EQ(unicodePkgBytes, asciiPkgBytes);

    const GameEngine::ShellProcessResult inspectRun =
        GameEngine::RunProcessCaptured(exeUtf8, {"--inspect", GameEngine::PathToUtf8(unicodePkgPath)});
    ASSERT_EQ(inspectRun.exitCode, 0) << inspectRun.output;
    EXPECT_EQ(nlohmann::json::parse(inspectRun.output), parsedJson);

    const fs::path wgslSourcePath = unicodeDir / "stage.wgsl";
    constexpr std::string_view kWgslPayload = "@compute @workgroup_size(1) fn main() {}\n";
    ASSERT_TRUE(WriteTextFile(wgslSourcePath, kWgslPayload));

    const GameEngine::ShellProcessResult appendRun = GameEngine::RunProcessCaptured(
        exeUtf8,
        {"--append-chunk", GameEngine::PathToUtf8(unicodePkgPath), "--chunk",
         "cs-wgsl=" + GameEngine::PathToUtf8(wgslSourcePath)});
    ASSERT_EQ(appendRun.exitCode, 0) << appendRun.output;

    const GameEngine::ShellProcessResult listBeforeStrip =
        GameEngine::RunProcessCaptured(exeUtf8, {"--list-chunks", GameEngine::PathToUtf8(unicodePkgPath)});
    ASSERT_EQ(listBeforeStrip.exitCode, 0) << listBeforeStrip.output;
    const nlohmann::json chunksBeforeStrip = nlohmann::json::parse(listBeforeStrip.output);
    EXPECT_TRUE(HasChunkNamed(chunksBeforeStrip, "meta-bin"));
    EXPECT_TRUE(HasChunkNamed(chunksBeforeStrip, "cs-spv"));
    EXPECT_TRUE(HasChunkNamed(chunksBeforeStrip, "cs-wgsl"));

    const fs::path extractedWgslPath = unicodeDir / "extracted.wgsl";
    const GameEngine::ShellProcessResult readChunkRun = GameEngine::RunProcessCaptured(
        exeUtf8,
        {"--read-chunk", GameEngine::PathToUtf8(unicodePkgPath), "--chunk",
         "cs-wgsl=" + GameEngine::PathToUtf8(extractedWgslPath)});
    ASSERT_EQ(readChunkRun.exitCode, 0) << readChunkRun.output;
    std::string extractedBytes;
    ASSERT_TRUE(ReadFileContents(extractedWgslPath, extractedBytes));
    EXPECT_EQ(extractedBytes, kWgslPayload);

    const GameEngine::ShellProcessResult stripRun =
        GameEngine::RunProcessCaptured(exeUtf8, {"--strip-spirv-with-wgsl", GameEngine::PathToUtf8(unicodePkgPath)});
    ASSERT_EQ(stripRun.exitCode, 0) << stripRun.output;

    const GameEngine::ShellProcessResult listAfterStrip =
        GameEngine::RunProcessCaptured(exeUtf8, {"--list-chunks", GameEngine::PathToUtf8(unicodePkgPath)});
    ASSERT_EQ(listAfterStrip.exitCode, 0) << listAfterStrip.output;
    const nlohmann::json chunksAfterStrip = nlohmann::json::parse(listAfterStrip.output);
    EXPECT_TRUE(HasChunkNamed(chunksAfterStrip, "meta-bin"));
    EXPECT_FALSE(HasChunkNamed(chunksAfterStrip, "cs-spv"));
    EXPECT_TRUE(HasChunkNamed(chunksAfterStrip, "cs-wgsl"));

    // Recipe JSON path and the stage/output paths inside the recipe work under the same folder.
    const fs::path recipeOutPath = unicodeDir / "recipe_out.json";
    const fs::path recipePath = unicodeDir / "recipe.json";
    const nlohmann::json recipeJson = {
        {"cs", GameEngine::PathToUtf8(unicodeSpv)},
        {"out", GameEngine::PathToUtf8(recipeOutPath)},
    };
    ASSERT_TRUE(WriteTextFile(recipePath, recipeJson.dump()));

    const GameEngine::ShellProcessResult recipeRun =
        GameEngine::RunProcessCaptured(exeUtf8, {"--recipe", GameEngine::PathToUtf8(recipePath)});
    ASSERT_EQ(recipeRun.exitCode, 0) << recipeRun.output;
    ASSERT_TRUE(fs::exists(recipeOutPath));
    std::string recipeOutBytes;
    ASSERT_TRUE(ReadFileContents(recipeOutPath, recipeOutBytes));
    EXPECT_EQ(recipeOutBytes, asciiJsonBytes);
#endif
}

TEST(ShaderReflectCLIValidation, MissingFileUnderFolderOutsideTheCodePagePreservesUtf8PathInError)
{
#if !RENDERING_ENABLE_SPIRV_REFLECTION
    GTEST_SKIP() << "Reflection disabled";
#else
    const fs::path exePath = ShaderReflectExecutablePath();
    ASSERT_TRUE(fs::exists(exePath)) << "ShaderReflect not staged relative to test binary: "
                                     << GameEngine::PathToUtf8(exePath);

    const GameEngine::TestUtils::ScopedTempDir tempRoot(
        GameEngine::TestUtils::MakeUniqueTempDirectory("shader_reflect_utf8_missing"));
    const fs::path unicodeDir = tempRoot.Path() / GameEngine::PathFromUtf8(kFolderOutsideTheCodePage);
    ASSERT_TRUE(fs::create_directories(unicodeDir));

    const std::string exeUtf8 = GameEngine::PathToUtf8(exePath);
    const std::string folderNeedle(kFolderOutsideTheCodePage);

    const fs::path missingSpv = unicodeDir / "missing.comp.spv";
    const GameEngine::ShellProcessResult spvRun =
        GameEngine::RunProcessCaptured(exeUtf8, {"--cs", GameEngine::PathToNativeUtf8(missingSpv)});
    EXPECT_EQ(spvRun.exitCode, 3) << spvRun.output;
    EXPECT_NE(spvRun.output.find("Failed to read SPIR-V:"), std::string::npos) << spvRun.output;
    EXPECT_NE(spvRun.output.find(folderNeedle), std::string::npos) << spvRun.output;

    const fs::path missingRecipe = unicodeDir / "missing_recipe.json";
    const GameEngine::ShellProcessResult recipeRun =
        GameEngine::RunProcessCaptured(exeUtf8, {"--recipe", GameEngine::PathToNativeUtf8(missingRecipe)});
    EXPECT_EQ(recipeRun.exitCode, 7) << recipeRun.output;
    EXPECT_NE(recipeRun.output.find("Failed to open recipe:"), std::string::npos) << recipeRun.output;
    EXPECT_NE(recipeRun.output.find(folderNeedle), std::string::npos) << recipeRun.output;

    const fs::path missingPkg = unicodeDir / "missing.shaderpkg";
    const GameEngine::ShellProcessResult pkgRun =
        GameEngine::RunProcessCaptured(exeUtf8, {"--inspect", GameEngine::PathToNativeUtf8(missingPkg)});
    EXPECT_EQ(pkgRun.exitCode, 6) << pkgRun.output;
    EXPECT_NE(pkgRun.output.find("Failed to open package:"), std::string::npos) << pkgRun.output;
    EXPECT_NE(pkgRun.output.find(folderNeedle), std::string::npos) << pkgRun.output;
#endif
}

TEST(ShaderReflectCLIValidation, MalformedRecipeJsonReportsPathPositionAndExitsWithCode7)
{
#if !RENDERING_ENABLE_SPIRV_REFLECTION
    GTEST_SKIP() << "Reflection disabled";
#else
    const fs::path exePath = ShaderReflectExecutablePath();
    ASSERT_TRUE(fs::exists(exePath)) << "ShaderReflect not staged relative to test binary: "
                                     << GameEngine::PathToUtf8(exePath);

    const GameEngine::TestUtils::ScopedTempDir tempRoot(
        GameEngine::TestUtils::MakeUniqueTempDirectory("shader_reflect_malformed_recipe"));
    const std::string exeUtf8 = GameEngine::PathToUtf8(exePath);

    // Truncated object: 17 bytes, parse error at byte 18 (end of input).
    const fs::path truncatedRecipe = tempRoot.Path() / "truncated_recipe.json";
    ASSERT_TRUE(WriteTextFile(truncatedRecipe, R"({"name": "broken")"));
    const std::string truncatedPathUtf8 = GameEngine::PathToNativeUtf8(truncatedRecipe);
    const GameEngine::ShellProcessResult truncatedRun =
        GameEngine::RunProcessCaptured(exeUtf8, {"--recipe", truncatedPathUtf8});
    EXPECT_EQ(truncatedRun.exitCode, 7) << truncatedRun.output;
    EXPECT_TRUE(IsSingleErrorLine(truncatedRun.output)) << truncatedRun.output;
    EXPECT_NE(truncatedRun.output.find("Failed to parse recipe:"), std::string::npos) << truncatedRun.output;
    EXPECT_NE(truncatedRun.output.find(truncatedPathUtf8), std::string::npos) << truncatedRun.output;
    EXPECT_NE(truncatedRun.output.find("(byte 18)"), std::string::npos) << truncatedRun.output;

    // Empty file: 0 bytes, parse error at byte 1 (end of input).
    const fs::path emptyRecipe = tempRoot.Path() / "empty_recipe.json";
    ASSERT_TRUE(WriteTextFile(emptyRecipe, ""));
    const std::string emptyPathUtf8 = GameEngine::PathToNativeUtf8(emptyRecipe);
    const GameEngine::ShellProcessResult emptyRun =
        GameEngine::RunProcessCaptured(exeUtf8, {"--recipe", emptyPathUtf8});
    EXPECT_EQ(emptyRun.exitCode, 7) << emptyRun.output;
    EXPECT_TRUE(IsSingleErrorLine(emptyRun.output)) << emptyRun.output;
    EXPECT_NE(emptyRun.output.find("Failed to parse recipe:"), std::string::npos) << emptyRun.output;
    EXPECT_NE(emptyRun.output.find(emptyPathUtf8), std::string::npos) << emptyRun.output;
    EXPECT_NE(emptyRun.output.find("(byte 1)"), std::string::npos) << emptyRun.output;

    // Numeric overflow: triggers nlohmann::json::out_of_range (base json::exception catch).
    const fs::path overflowRecipe = tempRoot.Path() / "overflow_recipe.json";
    ASSERT_TRUE(WriteTextFile(overflowRecipe, R"({"n": 1e999})"));
    const std::string overflowPathUtf8 = GameEngine::PathToNativeUtf8(overflowRecipe);
    const GameEngine::ShellProcessResult overflowRun =
        GameEngine::RunProcessCaptured(exeUtf8, {"--recipe", overflowPathUtf8});
    EXPECT_EQ(overflowRun.exitCode, 7) << overflowRun.output;
    EXPECT_TRUE(IsSingleErrorLine(overflowRun.output)) << overflowRun.output;
    EXPECT_NE(overflowRun.output.find("Failed to parse recipe:"), std::string::npos) << overflowRun.output;
    EXPECT_NE(overflowRun.output.find(overflowPathUtf8), std::string::npos) << overflowRun.output;
    EXPECT_NE(overflowRun.output.find("number overflow"), std::string::npos) << overflowRun.output;
#endif
}

TEST(ShaderReflectCLIValidation, NonObjectRecipeJsonReportsPathAndExitsWithCode7)
{
#if !RENDERING_ENABLE_SPIRV_REFLECTION
    GTEST_SKIP() << "Reflection disabled";
#else
    const fs::path exePath = ShaderReflectExecutablePath();
    ASSERT_TRUE(fs::exists(exePath)) << "ShaderReflect not staged relative to test binary: "
                                     << GameEngine::PathToUtf8(exePath);

    const GameEngine::TestUtils::ScopedTempDir tempRoot(
        GameEngine::TestUtils::MakeUniqueTempDirectory("shader_reflect_non_object_recipe"));
    const std::string exeUtf8 = GameEngine::PathToUtf8(exePath);

    const fs::path arrayRecipe = tempRoot.Path() / "array_recipe.json";
    ASSERT_TRUE(WriteTextFile(arrayRecipe, "[1, 2, 3]"));
    const std::string arrayPathUtf8 = GameEngine::PathToNativeUtf8(arrayRecipe);
    const GameEngine::ShellProcessResult arrayRun =
        GameEngine::RunProcessCaptured(exeUtf8, {"--recipe", arrayPathUtf8});
    EXPECT_EQ(arrayRun.exitCode, 7) << arrayRun.output;
    EXPECT_TRUE(IsSingleErrorLine(arrayRun.output)) << arrayRun.output;
    EXPECT_NE(arrayRun.output.find("Failed to parse recipe:"), std::string::npos) << arrayRun.output;
    EXPECT_NE(arrayRun.output.find(arrayPathUtf8), std::string::npos) << arrayRun.output;
    EXPECT_NE(arrayRun.output.find("expected a JSON object"), std::string::npos) << arrayRun.output;
#endif
}

TEST(ShaderReflectCLIValidation, WrongTypeRecipeFieldsReportFieldExpectedTypeAndPathWithCode7)
{
#if !RENDERING_ENABLE_SPIRV_REFLECTION
    GTEST_SKIP() << "Reflection disabled";
#else
    const fs::path exePath = ShaderReflectExecutablePath();
    ASSERT_TRUE(fs::exists(exePath)) << "ShaderReflect not staged relative to test binary: "
                                     << GameEngine::PathToUtf8(exePath);

    fs::path sourceSpv;
    ASSERT_TRUE(GameEngine::Rendering::Tests::ResolveShaderPath("pc_compute.comp.spv", sourceSpv))
        << "pc_compute.comp.spv not found in CompileShaders output";

    const GameEngine::TestUtils::ScopedTempDir tempRoot(
        GameEngine::TestUtils::MakeUniqueTempDirectory("shader_reflect_recipe_field_types"));
    const std::string exeUtf8 = GameEngine::PathToUtf8(exePath);
    const std::string spvUtf8 = GameEngine::PathToUtf8(fs::absolute(sourceSpv));

    const fs::path numberCsRecipe = tempRoot.Path() / "cs_number.json";
    ASSERT_TRUE(WriteTextFile(numberCsRecipe, R"({"cs": 5})"));
    ExpectBadRecipeField(exeUtf8, numberCsRecipe, {}, "cs", "number");

    const fs::path objectCsRecipe = tempRoot.Path() / "cs_object.json";
    ASSERT_TRUE(WriteTextFile(objectCsRecipe, R"({"cs": {"path": "x.spv"}})"));
    ExpectBadRecipeField(exeUtf8, objectCsRecipe, {}, "cs", "object");

    const fs::path boolMsRecipe = tempRoot.Path() / "ms_bool.json";
    ASSERT_TRUE(WriteTextFile(boolMsRecipe, R"({"ms": true})"));
    ExpectBadRecipeField(exeUtf8, boolMsRecipe, {}, "ms", "boolean");

    const fs::path boolFsRecipe = tempRoot.Path() / "fs_bool.json";
    ASSERT_TRUE(WriteTextFile(boolFsRecipe, R"({"fs": false})"));
    ExpectBadRecipeField(exeUtf8, boolFsRecipe, {}, "fs", "boolean");

    const fs::path unicodeDir = tempRoot.Path() / GameEngine::PathFromUtf8(kFolderOutsideTheCodePage);
    ASSERT_TRUE(fs::create_directories(unicodeDir));
    const fs::path nullGsRecipe = unicodeDir / "gs_null.json";
    ASSERT_TRUE(WriteTextFile(nullGsRecipe, R"({"gs": null})"));
    ExpectBadRecipeField(exeUtf8, nullGsRecipe, {}, "gs", "null");

    const fs::path arrayOutRecipe = tempRoot.Path() / "out_array.json";
    const nlohmann::json arrayOutJson = {
        {"cs", spvUtf8},
        {"out", nlohmann::json::array({1})},
    };
    ASSERT_TRUE(WriteTextFile(arrayOutRecipe, arrayOutJson.dump()));
    ExpectBadRecipeField(exeUtf8, arrayOutRecipe, {}, "out", "array");

    // Wrong-type recipe fields must still fail with exit code 7 when a CLI flag provides the same key.
    const fs::path cliOutPath = tempRoot.Path() / "should_not_exist.json";
    const fs::path numberOutRecipe = tempRoot.Path() / "out_number.json";
    ASSERT_TRUE(WriteTextFile(numberOutRecipe, R"({"out": 123})"));
    ExpectBadRecipeField(exeUtf8, numberOutRecipe, {"--cs", spvUtf8, "--out", GameEngine::PathToUtf8(cliOutPath)},
                         "out", "number");
    EXPECT_FALSE(fs::exists(cliOutPath));

    const fs::path nullVsRecipe = tempRoot.Path() / "vs_null.json";
    ASSERT_TRUE(WriteTextFile(nullVsRecipe, R"({"vs": null})"));
    ExpectBadRecipeField(exeUtf8, nullVsRecipe, {"--cs", spvUtf8}, "vs", "null");
#endif
}

TEST(ShaderReflectCLIValidation, HelpListsImplementedFlagsAndExitCodes)
{
#if !RENDERING_ENABLE_SPIRV_REFLECTION
    GTEST_SKIP() << "Reflection disabled";
#else
    const fs::path exePath = ShaderReflectExecutablePath();
    ASSERT_TRUE(fs::exists(exePath)) << "ShaderReflect not staged relative to test binary: "
                                     << GameEngine::PathToUtf8(exePath);

    const CapturedStreamsResult run = RunProcessWithSeparateStreams(GameEngine::PathToUtf8(exePath), {"--help"});
    EXPECT_EQ(run.ExitCode, 0) << "stdout:\n" << run.StdoutText << "\nstderr:\n" << run.StderrText;
    EXPECT_TRUE(run.StderrText.empty()) << run.StderrText;
    EXPECT_TRUE(IsStrictAsciiText(run.StdoutText)) << run.StdoutText;

    constexpr std::array<std::string_view, 14> kImplementedFlags = {
        "--vs",        "--fs",          "--cs",         "--ms",          "--gs",
        "--out",       "--recipe",      "--inspect",    "--list-chunks", "--read-chunk",
        "--append-chunk", "--chunk",    "--strip-spirv-with-wgsl", "--help",
    };
    for (const std::string_view flag : kImplementedFlags)
    {
        EXPECT_NE(run.StdoutText.find(flag), std::string::npos) << "missing flag " << flag << " in:\n"
                                                                << run.StdoutText;
    }

    constexpr std::array<std::string_view, 6> kRemovedPlannedFlags = {
        "--in ", "--stage ", "--merge", "--bundle", "--stages", "--validate",
    };
    for (const std::string_view flag : kRemovedPlannedFlags)
    {
        EXPECT_EQ(run.StdoutText.find(flag), std::string::npos) << "unexpected flag " << flag << " in:\n"
                                                                << run.StdoutText;
    }

    EXPECT_NE(run.StdoutText.find("Exit codes:"), std::string::npos) << run.StdoutText;
    for (int code = 0; code <= 8; ++code)
    {
        EXPECT_TRUE(HasExitCodeLine(run.StdoutText, code)) << "missing exit code " << code << " in:\n"
                                                           << run.StdoutText;
    }
#endif
}
