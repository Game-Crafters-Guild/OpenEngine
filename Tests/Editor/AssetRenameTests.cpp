#include <gtest/gtest.h>

#include "Assets/AssetPathPlacement.h"
#include "Assets/AssetRename.h"
#include "Assets/AssetRenameController.h"
#include "InspectorLayoutFixture.h"
#include "EditorContextMenu/DirectoryMenuEditItems.h"
#include "NetworkPathOf.h"
#include "RecordingContextMenu.h"
#include "SceneViewNoticeRecorder.h"
#include "UndoStepAt.h"
#include "UndoRedo/CreateAssetFileCommand.h"
#include "UndoRedo/RenameAssetCommand.h"
#include "UndoRedo/UndoRedoService.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Engine/Rendering/ShaderCompileErrorLog.h"
#include "FileSystem/FileReadQueue.h"
#include "FileSystem/FileSystem.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Platform/ContextMenu.h"
#include "UI/Controls/Label.h"
#include "UI/StyleProperties.h"
#include "Types/PathUtils.h"

#include "../ActDuringCopy.h"
#include "../EarlierProjectSession.h"
#include "../ScopedFileRangeHold.h"
#include "../TestLinks.h"
#include "../TestTempDir.h"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace GameEngine::Editor;
using GameEngine::TestUtils::ActDuringCopy;
using GameEngine::TestUtils::MakeNewFile;
using GameEngine::TestUtils::MakeUniqueTempDirectory;

namespace {

// The GUID Create -> Surface Shader stamps into the companion material: the
// shader's path-derived identity at creation.
constexpr const char* kPairShaderGuid = "0f6d3e4a-1b2c-4d5e-8f90-a1b2c3d4e5f6";

std::string ReadAll(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

class AssetRenameTests : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_Dir = MakeUniqueTempDirectory("asset_rename");
        std::filesystem::create_directories(m_Dir);
    }
    void TearDown() override
    {
        std::error_code ec;
        std::filesystem::remove_all(m_Dir, ec);
    }

    std::filesystem::path Write(const char* name, const std::string& text)
    {
        const std::filesystem::path path = m_Dir / name;
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << text;
        return path;
    }

    // The pair `Create -> Surface Shader` writes: same stem, material naming the shader
    // by path and by GUID.
    std::filesystem::path WriteSurfacePair(const char* stem)
    {
        const std::string shaderName = std::string(stem) + ".glsl";
        Write((std::string(stem) + ".material").c_str(),
              "{\n  \"materialName\": \"" + std::string(stem) + "\",\n  \"surfaceShader\": \"" + shaderName +
                  "\",\n  \"surfaceShaderGuid\": \"" + std::string(kPairShaderGuid) + "\"\n}\n");
        return Write(shaderName.c_str(), "void Surface() {}\n");
    }

    std::filesystem::path m_Dir;
};

// Plan paths can arrive project-relative (the browser's form), while records
// keyed by an asset's registry path — the shader compile error log — carry the
// registry's canonical ABSOLUTE form. These tests run against a real registry
// with the fixture directory mounted as the project source, so ProjectRoot()
// resolves relative paths exactly as the live editor does. (Fixture pattern:
// Engine/Tests/AssetRenamePathTests.cpp.)
class AssetRenameRegistryTests : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_Dir = MakeUniqueTempDirectory("asset_rename_registry");
        std::filesystem::create_directories(m_Dir);
        m_Pool = std::make_unique<JobSystem::WorkStealingThreadPool>(2);
        m_ReadQueue = std::make_unique<GameEngine::FileSystem::FileReadQueue>(*m_Pool);
        m_Assets = std::make_unique<GameEngine::AssetManager>();
        ASSERT_TRUE(m_Assets->Initialize(m_ReadQueue.get()));
    }

    void TearDown() override
    {
        m_Assets.reset();
        m_ReadQueue.reset();
        m_Pool.reset();
        std::error_code ec;
        std::filesystem::remove_all(m_Dir, ec);
    }

    void RegisterProjectSource()
    {
        GameEngine::AssetSourceDesc source;
        source.Alias = "project"; // sets ProjectRoot(): relative lookups rebase against it
        source.Root = m_Dir;
        source.DerivedIdentity = true;
        source.RequiresScan = true;
        source.AuthoritativeDbFile = m_Dir / "AssetDatabase.assetdb";
        source.CacheRoot = m_Dir / ".Cache";
        GameEngine::TestUtils::LeaveDatabaseOfEarlierSession(source.AuthoritativeDbFile);
        ASSERT_TRUE(m_Assets->RegisterSource(source));
        m_Assets->WaitForStartupScan("project");
    }

    std::filesystem::path WriteMaterial(const char* name)
    {
        const std::filesystem::path path = m_Dir / name;
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << "{\n  \"surfaceShader\": \"NewSurface.glsl\"\n}\n";
        return path;
    }

    std::filesystem::path m_Dir;
    std::unique_ptr<JobSystem::WorkStealingThreadPool> m_Pool;
    std::unique_ptr<GameEngine::FileSystem::FileReadQueue> m_ReadQueue;
    std::unique_ptr<GameEngine::AssetManager> m_Assets;
};

} // namespace

TEST_F(AssetRenameTests, AcceptsAnOrdinaryName)
{
    const std::filesystem::path mat = Write("Foo.material", "{}");
    EXPECT_TRUE(ValidateAssetRename("Caf\xC3\xA9 \xCE\xA9", mat).Ok) << "letters of any language";
    const AssetRenameValidation v = ValidateAssetRename("Wood Planks_02", mat);
    EXPECT_TRUE(v.Ok);
    EXPECT_TRUE(v.Reason.empty());
}

// A slow second click on a selected row opens its rename field with this name. A folder of four Hebrew letters and a
// file of a CJK letter and four Hebrew letters: no single-byte Windows code page holds them together.
TEST_F(AssetRenameTests, TheEditableNameOfANameOutsideTheCodePageIsUtf8)
{
    const std::string folderName = "\xD7\x90\xD7\x91\xD7\x92\xD7\x93";
    const std::string fileStem = "\xE4\xB8\xAD\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D";
    const std::filesystem::path folder = m_Dir / GameEngine::PathFromUtf8(folderName);
    std::filesystem::create_directories(folder);
    const std::filesystem::path file = folder / GameEngine::PathFromUtf8(fileStem + ".css");
    std::ofstream(file, std::ios::binary) << "{}";

    EXPECT_EQ(AssetRenameEditableName(folder), folderName);
    EXPECT_EQ(AssetRenameEditableName(file), fileStem);
}

TEST_F(AssetRenameTests, RejectsEmptyAndBlankNamesWithAReason)
{
    const std::filesystem::path mat = Write("Foo.material", "{}");
    for (const char* stem : {"", "   ", "\t"})
    {
        const AssetRenameValidation v = ValidateAssetRename(stem, mat);
        EXPECT_FALSE(v.Ok) << "'" << stem << "'";
        EXPECT_FALSE(v.Reason.empty()) << "'" << stem << "'";
    }
}

TEST_F(AssetRenameTests, RejectsSeparatorsAndCharactersNoFilesystemAccepts)
{
    const std::filesystem::path mat = Write("Foo.material", "{}");
    for (const char* stem : {"a/b", "a\\b", "a:b", "a*b", "a?b", "a\"b", "a<b", "a>b", "a|b", "a\x01b"})
    {
        const AssetRenameValidation v = ValidateAssetRename(stem, mat);
        EXPECT_FALSE(v.Ok) << "'" << stem << "'";
        EXPECT_FALSE(v.Reason.empty()) << "'" << stem << "'";
    }
}

TEST_F(AssetRenameTests, RejectsHiddenFileDotsAndTrailingDotOrSpace)
{
    const std::filesystem::path mat = Write("Foo.material", "{}");
    EXPECT_FALSE(ValidateAssetRename(".hidden", mat).Ok);
    EXPECT_FALSE(ValidateAssetRename(" lead", mat).Ok);
    EXPECT_FALSE(ValidateAssetRename("trail ", mat).Ok);
    EXPECT_FALSE(ValidateAssetRename("trail.", mat).Ok);
    EXPECT_TRUE(ValidateAssetRename("dotted.name", mat).Ok);
}

TEST_F(AssetRenameTests, RejectsWindowsReservedNamesCaseInsensitively)
{
    const std::filesystem::path mat = Write("Foo.material", "{}");
    for (const char* stem : {"CON", "con", "Nul", "COM1", "lpt9", "con.old"})
    {
        const AssetRenameValidation v = ValidateAssetRename(stem, mat);
        EXPECT_FALSE(v.Ok) << stem;
        EXPECT_NE(v.Reason.find("reserved"), std::string::npos) << stem;
    }
    EXPECT_TRUE(ValidateAssetRename("CON1", mat).Ok);
    EXPECT_TRUE(ValidateAssetRename("Console", mat).Ok);
}

TEST_F(AssetRenameTests, RejectsANameAlreadyTakenBySiblingAndNamesTheFile)
{
    const std::filesystem::path mat = Write("Foo.material", "{}");
    Write("Taken.material", "{}");
    const AssetRenameValidation v = ValidateAssetRename("Taken", mat);
    EXPECT_FALSE(v.Ok);
    EXPECT_NE(v.Reason.find("Taken.material"), std::string::npos) << v.Reason;
    // A different extension is a different file: no collision.
    Write("Free.glsl", "");
    EXPECT_TRUE(ValidateAssetRename("Free", mat).Ok);
}

TEST_F(AssetRenameTests, AllowsRenamingAFileToItsOwnNameInAnotherCase)
{
    const std::filesystem::path mat = Write("Foo.material", "{}");
    EXPECT_TRUE(ValidateAssetRename("foo", mat).Ok);
    EXPECT_TRUE(ValidateAssetRename("FOO", mat).Ok);
}

TEST_F(AssetRenameTests, PairedMaterialIsFoundOnlyWhenItNamesTheShader)
{
    const std::filesystem::path paired = WriteSurfacePair("Rock");
    EXPECT_EQ(FindPairedSurfaceShaderMaterial(paired), m_Dir / "Rock.material");

    // Same stem, but the material points at some other surface: not a pair.
    Write("Loner.material", "{\n  \"surfaceShader\": \"Surfaces/standard_pbr.glsl\"\n}\n");
    const std::filesystem::path loner = Write("Loner.glsl", "");
    EXPECT_TRUE(FindPairedSurfaceShaderMaterial(loner).empty());

    // No material at all, and a non-shader asset never has a companion.
    const std::filesystem::path alone = Write("Alone.glsl", "");
    EXPECT_TRUE(FindPairedSurfaceShaderMaterial(alone).empty());
    EXPECT_TRUE(FindPairedSurfaceShaderMaterial(m_Dir / "Rock.material").empty());
}

#if defined(_WIN32)
// A program that saves the material has the right to delete it, and refuses a reader that does not share this right. The
// material is read and found.
TEST_F(AssetRenameTests, PairedMaterialIsFoundWhileAnotherProgramHasTheRightToDeleteIt)
{
    const std::filesystem::path shader = WriteSurfacePair("Rock");
    const std::filesystem::path material = m_Dir / "Rock.material";
    const HANDLE saver = ::CreateFileW(material.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                       nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(saver, INVALID_HANDLE_VALUE);
    EXPECT_EQ(FindPairedSurfaceShaderMaterial(shader), material);
    ::CloseHandle(saver);
}
#endif

TEST_F(AssetRenameTests, RejectsARenameWhosePairedMaterialWouldCollide)
{
    const std::filesystem::path shader = WriteSurfacePair("Rock");
    Write("Stone.material", "{}");
    const AssetRenameValidation v = ValidateAssetRename("Stone", shader);
    EXPECT_FALSE(v.Ok);
    EXPECT_NE(v.Reason.find("Stone.material"), std::string::npos) << v.Reason;
}

TEST_F(AssetRenameTests, PlanCarriesTheCompanionForASurfaceShader)
{
    const std::filesystem::path shader = WriteSurfacePair("Rock");
    const AssetRenamePlan plan = PlanAssetRename(shader, "Stone");
    EXPECT_EQ(plan.From, shader);
    EXPECT_EQ(plan.To, m_Dir / "Stone.glsl");
    ASSERT_TRUE(plan.HasCompanion());
    EXPECT_EQ(plan.CompanionFrom, m_Dir / "Rock.material");
    EXPECT_EQ(plan.CompanionTo, m_Dir / "Stone.material");

    const AssetRenamePlan solo = PlanAssetRename(m_Dir / "Rock.material", "Stone");
    EXPECT_FALSE(solo.HasCompanion());
    EXPECT_EQ(solo.To, m_Dir / "Stone.material");
}

TEST_F(AssetRenameTests, RewriteReplacesOnlyTheFilenameOfTheReference)
{
    const std::filesystem::path mat =
        Write("Foo.material", "{\n  \"surfaceShader\": \"shaders/Foo.glsl\"\n}\n");
    EXPECT_TRUE(RewriteMaterialShaderReferences(mat, "Foo.glsl", "Bar.glsl"));
    EXPECT_NE(ReadAll(mat).find("\"surfaceShader\": \"shaders/Bar.glsl\""), std::string::npos) << ReadAll(mat);

    // A reference to some other shader is left alone and reported as untouched.
    EXPECT_FALSE(RewriteMaterialShaderReferences(mat, "Foo.glsl", "Baz.glsl"));
    EXPECT_NE(ReadAll(mat).find("shaders/Bar.glsl"), std::string::npos);
}

// Under derived identity the GUID Create stamped belongs to the shader's OLD
// path: kept across the rename it would name whatever file next claims that
// path (the next Create -> Surface Shader). The rewrite drops it; the path
// carries the reference until the next save refills the GUID from it.
TEST_F(AssetRenameTests, RewriteDropsTheShaderGuidThePathSupersedes)
{
    const std::filesystem::path mat = Write(
        "Foo.material",
        "{\n  \"surfaceShader\": \"Foo.glsl\",\n  \"surfaceShaderGuid\": \"" + std::string(kPairShaderGuid) + "\"\n}\n");
    EXPECT_TRUE(RewriteMaterialShaderReferences(mat, "Foo.glsl", "Bar.glsl"));
    const std::string text = ReadAll(mat);
    EXPECT_NE(text.find("\"surfaceShader\": \"Bar.glsl\""), std::string::npos) << text;
    EXPECT_EQ(text.find("surfaceShaderGuid"), std::string::npos) << text;
}

// The inspector points the vertex-modifier pair at the surface shader's file when
// that file carries both stages, so the rename follows it there too; a vertex
// modifier naming another file is left alone, GUID included.
TEST_F(AssetRenameTests, RewriteFollowsTheVertexModifierPairToTheSameFile)
{
    const std::filesystem::path coupled = Write(
        "Foo.material",
        "{\n  \"surfaceShader\": \"Foo.glsl\",\n  \"surfaceShaderGuid\": \"" + std::string(kPairShaderGuid) +
            "\",\n  \"vertexModifier\": \"Foo.glsl\",\n  \"vertexModifierGuid\": \"" + std::string(kPairShaderGuid) +
            "\"\n}\n");
    EXPECT_TRUE(RewriteMaterialShaderReferences(coupled, "Foo.glsl", "Bar.glsl"));
    std::string text = ReadAll(coupled);
    EXPECT_NE(text.find("\"surfaceShader\": \"Bar.glsl\""), std::string::npos) << text;
    EXPECT_NE(text.find("\"vertexModifier\": \"Bar.glsl\""), std::string::npos) << text;
    EXPECT_EQ(text.find("Guid"), std::string::npos) << text;

    const std::filesystem::path separate = Write(
        "Solo.material",
        "{\n  \"surfaceShader\": \"Solo.glsl\",\n  \"vertexModifier\": \"Waves.glsl\",\n  \"vertexModifierGuid\": \"" +
            std::string(kPairShaderGuid) + "\"\n}\n");
    EXPECT_TRUE(RewriteMaterialShaderReferences(separate, "Solo.glsl", "Stone.glsl"));
    text = ReadAll(separate);
    EXPECT_NE(text.find("\"surfaceShader\": \"Stone.glsl\""), std::string::npos) << text;
    EXPECT_NE(text.find("\"vertexModifier\": \"Waves.glsl\""), std::string::npos) << text;
    EXPECT_NE(text.find("\"vertexModifierGuid\": \"" + std::string(kPairShaderGuid) + "\""), std::string::npos)
        << text;
}

#if defined(_WIN32)
// Another program holds the material, so it can be neither written past its end nor replaced: the
// rewrite returns false and the file keeps its bytes.
TEST_F(AssetRenameTests, RewriteOfAMaterialAnotherProgramHoldsFailsAndKeepsTheFile)
{
    const std::string authored = "{\"surfaceShader\":\"Foo.glsl\"}";
    const std::filesystem::path mat = Write("Foo.material", authored);
    const GameEngine::TestUtils::ScopedFileRangeHold hold(mat, authored.size());
    ASSERT_TRUE(hold.IsHeld());

    EXPECT_FALSE(RewriteMaterialShaderReferences(mat, "Foo.glsl", "Bar.glsl"));
    EXPECT_EQ(ReadAll(mat), authored) << "the failed rewrite changed the file";
}
#endif

TEST_F(AssetRenameTests, MaterialNameFollowsTheStemOnlyWhileItStillMatches)
{
    const std::filesystem::path mat = Write("Foo.material", "{\n  \"materialName\": \"Foo\"\n}\n");
    EXPECT_TRUE(RewriteMaterialName(mat, "Foo", "Bar"));
    EXPECT_NE(ReadAll(mat).find("\"materialName\": \"Bar\""), std::string::npos) << ReadAll(mat);

    // A hand-edited display name is the user's; a rename leaves it alone.
    const std::filesystem::path custom = Write("Custom.material", "{\n  \"materialName\": \"Shiny\"\n}\n");
    EXPECT_FALSE(RewriteMaterialName(custom, "Custom", "Other"));
    EXPECT_NE(ReadAll(custom).find("\"materialName\": \"Shiny\""), std::string::npos);
}

// A material in a folder of four Hebrew letters renamed to a CJK letter and four Hebrew letters, which no single-byte
// Windows code page holds together: the file on disk has those code points, its display name follows, and undo and
// redo move it back and forth. Through the code page, the new name becomes other characters or the rename throws.
TEST_F(AssetRenameTests, ARenameToANameOutsideTheCodePageKeepsItsLettersThroughUndoAndRedo)
{
    const std::filesystem::path folder = m_Dir / GameEngine::PathFromUtf8("\xD7\x90\xD7\x91\xD7\x92\xD7\x93");
    std::filesystem::create_directories(folder);
    const std::filesystem::path rock = folder / "Rock.material";
    std::ofstream(rock, std::ios::binary) << "{\n  \"materialName\": \"Rock\"\n}\n";
    const std::string newName = "\xE4\xB8\xAD\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D";
    const std::u16string newFileName = u"中שלום.material";

    ASSERT_TRUE(ValidateAssetRename(newName, rock).Ok);
    RenameAssetCommand command(PlanAssetRename(rock, newName), /*assets=*/nullptr, {});
    command.Do();
    std::vector<std::u16string> names;
    for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(folder))
        names.push_back(entry.path().filename().u16string());
    ASSERT_EQ(names, std::vector<std::u16string>{newFileName});
    EXPECT_NE(ReadAll(folder / newFileName).find("\"materialName\": \"" + newName + "\""), std::string::npos);

    command.Undo();
    EXPECT_TRUE(std::filesystem::exists(rock));
    EXPECT_FALSE(std::filesystem::exists(folder / newFileName));
    EXPECT_NE(ReadAll(rock).find("\"materialName\": \"Rock\""), std::string::npos);

    command.Redo();
    EXPECT_FALSE(std::filesystem::exists(rock));
    EXPECT_TRUE(std::filesystem::exists(folder / newFileName));
}

TEST_F(AssetRenameTests, CommandRenamesThePairRewritesTheReferenceAndUndoRestoresIt)
{
    const std::filesystem::path shader = WriteSurfacePair("Rock");
    std::vector<std::filesystem::path> renamedTo;
    RenameAssetCommand command(PlanAssetRename(shader, "Stone"), /*assets=*/nullptr,
                               [&renamedTo](const std::filesystem::path& p) { renamedTo.push_back(p); });

    command.Do();
    EXPECT_TRUE(std::filesystem::exists(m_Dir / "Stone.glsl"));
    EXPECT_TRUE(std::filesystem::exists(m_Dir / "Stone.material"));
    EXPECT_FALSE(std::filesystem::exists(m_Dir / "Rock.glsl"));
    EXPECT_FALSE(std::filesystem::exists(m_Dir / "Rock.material"));
    EXPECT_NE(ReadAll(m_Dir / "Stone.material").find("\"surfaceShader\": \"Stone.glsl\""), std::string::npos);
    EXPECT_NE(ReadAll(m_Dir / "Stone.material").find("\"materialName\": \"Stone\""), std::string::npos);
    EXPECT_EQ(ReadAll(m_Dir / "Stone.material").find("surfaceShaderGuid"), std::string::npos)
        << "the shader's old-path GUID must not survive the pair rename";
    ASSERT_EQ(renamedTo.size(), 1u);
    EXPECT_EQ(renamedTo.back(), m_Dir / "Stone.glsl");

    command.Undo();
    EXPECT_TRUE(std::filesystem::exists(m_Dir / "Rock.glsl"));
    EXPECT_TRUE(std::filesystem::exists(m_Dir / "Rock.material"));
    EXPECT_FALSE(std::filesystem::exists(m_Dir / "Stone.glsl"));
    EXPECT_NE(ReadAll(m_Dir / "Rock.material").find("\"surfaceShader\": \"Rock.glsl\""), std::string::npos);
    EXPECT_NE(ReadAll(m_Dir / "Rock.material").find("\"materialName\": \"Rock\""), std::string::npos);
    ASSERT_EQ(renamedTo.size(), 2u);
    EXPECT_EQ(renamedTo.back(), m_Dir / "Rock.glsl");

    command.Redo();
    EXPECT_TRUE(std::filesystem::exists(m_Dir / "Stone.glsl"));
    EXPECT_NE(ReadAll(m_Dir / "Stone.material").find("\"surfaceShader\": \"Stone.glsl\""), std::string::npos);
    EXPECT_EQ(renamedTo.size(), 3u);
}

// The rename changes names inside the material, and the older undo steps of the material only write where they find the
// bytes that they left. So the undo gives the file its bytes back, with the author's own order and spaces, also those
// that a pull brought before the redo. A material that another program changed since the rename gets only its names.
TEST_F(AssetRenameTests, AnUndoGivesTheRenamedMaterialItsBytesBack)
{
    const std::string authored = "{ \"surfaceShader\": \"Rock.glsl\",\n    \"surfaceShaderGuid\": \"" +
                                 std::string(kPairShaderGuid) + "\",\n  \"materialName\": \"Rock\" }";
    const std::filesystem::path shader = WriteSurfacePair("Rock");
    const std::filesystem::path material = Write("Rock.material", authored);
    for (const std::filesystem::path& renamed : {shader, material})
    {
        SCOPED_TRACE(renamed.filename().string());
        RenameAssetCommand command(PlanAssetRename(renamed, "Stone"), /*assets=*/nullptr, {});
        EXPECT_FALSE(command.HoldsFileContent()) << "nothing is renamed yet";
        command.Do();
        const std::string changed = ReadAll(m_Dir / "Stone.material");
        ASSERT_NE(changed, authored);
        EXPECT_EQ(command.EstimateMemoryBytes(), authored.size());
        EXPECT_TRUE(command.HoldsFileContent()) << "a scene that loads again would drop the only copy of the old bytes";
        command.Undo();
        EXPECT_EQ(ReadAll(material), authored);
        command.Redo();
        EXPECT_EQ(ReadAll(m_Dir / "Stone.material"), changed);
        command.Undo();

        const std::string pulled = authored.substr(0, authored.rfind('}')) + ", \"alphaCutoff\": 0.25 }";
        Write("Rock.material", pulled);
        command.Redo();
        command.Undo();
        EXPECT_EQ(ReadAll(material), pulled);

        command.Redo();
        Write("Stone.material", changed.substr(0, changed.rfind('}')) + ", \"doubleSided\": true }");
        command.Undo();
        EXPECT_NE(ReadAll(material).find("\"materialName\": \"Rock\""), std::string::npos);
        EXPECT_NE(ReadAll(material).find("\"doubleSided\": true"), std::string::npos)
            << "the undo lost the other change";
        Write("Rock.material", authored);
    }
}

// An undo into a name that another file has taken since the rename would
// destroy that file. The command refuses and says what to do, and both files
// survive. When the name is free, the next undo gives it back.
TEST_F(AssetRenameTests, UndoIntoAnOccupiedNameRefusesAndPreservesBothFiles)
{
    const std::filesystem::path mat = Write("Rock.material", "{\n  \"materialName\": \"Rock\"\n}\n");
    RenameAssetCommand command(PlanAssetRename(mat, "Stone"), /*assets=*/nullptr, {});
    command.Do();
    ASSERT_TRUE(std::filesystem::exists(m_Dir / "Stone.material"));

    // A file re-created at the old name (externally, or by Create > Material).
    Write("Rock.material", "{\n  \"materialName\": \"Occupant\"\n}\n");

    EXPECT_EQ(command.TryUndo(), ReplayResult::Refused);
    EXPECT_EQ(TestStubs::LastSceneViewNotice(),
              "\"Stone.material\" was not renamed to \"Rock.material\", because that name is taken. Use the file "
              "manager of your system to move the file or folder that has it to another folder, then undo again.");
    EXPECT_TRUE(std::filesystem::exists(m_Dir / "Stone.material"));
    EXPECT_NE(ReadAll(m_Dir / "Rock.material").find("\"materialName\": \"Occupant\""), std::string::npos)
        << "the occupying file must survive an undo into its name";
    EXPECT_NE(ReadAll(m_Dir / "Stone.material").find("\"materialName\": \"Stone\""), std::string::npos);

    ASSERT_TRUE(std::filesystem::remove(m_Dir / "Rock.material"));
    EXPECT_EQ(command.TryUndo(), ReplayResult::Written);
    EXPECT_NE(ReadAll(m_Dir / "Rock.material").find("\"materialName\": \"Rock\""), std::string::npos);
}

TEST_F(AssetRenameTests, RedoIntoAnOccupiedNameRefusesAndPreservesBothFiles)
{
    const std::filesystem::path mat = Write("Rock.material", "{\n  \"materialName\": \"Rock\"\n}\n");
    RenameAssetCommand command(PlanAssetRename(mat, "Stone"), /*assets=*/nullptr, {});
    command.Do();
    command.Undo();
    ASSERT_TRUE(std::filesystem::exists(m_Dir / "Rock.material"));

    Write("Stone.material", "{\n  \"materialName\": \"Occupant\"\n}\n");

    EXPECT_EQ(command.TryRedo(), ReplayResult::Refused);
    EXPECT_TRUE(std::filesystem::exists(m_Dir / "Rock.material"));
    EXPECT_NE(ReadAll(m_Dir / "Stone.material").find("\"materialName\": \"Occupant\""), std::string::npos)
        << "the occupying file must survive a redo into its name";
    EXPECT_NE(ReadAll(m_Dir / "Rock.material").find("\"materialName\": \"Rock\""), std::string::npos);

    // The undo of a rename that was refused passes the step over, so it takes no name from the occupant.
    RenameAssetCommand refused(PlanAssetRename(mat, "Stone"), /*assets=*/nullptr, {});
    refused.Do();
    std::filesystem::remove(mat);
    EXPECT_EQ(refused.TryUndo(), ReplayResult::PassedOver);
    EXPECT_NE(ReadAll(m_Dir / "Stone.material").find("\"materialName\": \"Occupant\""), std::string::npos);
}

// The user moved the renamed file away. The history goes on, and a file that has the old name now stays.
TEST_F(AssetRenameTests, UndoOfARenameWhoseFileIsGoneIsPassedOver)
{
    const std::filesystem::path mat = Write("Rock.material", "{\n  \"materialName\": \"Rock\"\n}\n");
    RenameAssetCommand command(PlanAssetRename(mat, "Stone"), /*assets=*/nullptr, {});
    command.Do();
    ASSERT_TRUE(std::filesystem::remove(m_Dir / "Stone.material"));
    Write("Rock.material", "{\n  \"materialName\": \"Occupant\"\n}\n");

    EXPECT_EQ(command.TryUndo(), ReplayResult::PassedOver);
    EXPECT_EQ(command.TryRedo(), ReplayResult::PassedOver);
    EXPECT_NE(ReadAll(m_Dir / "Rock.material").find("\"materialName\": \"Occupant\""), std::string::npos);
    EXPECT_FALSE(std::filesystem::exists(m_Dir / "Stone.material"));
}

// Another program holds the material of the pair. The shader gets its old name back, so the pair stays together.
TEST_F(AssetRenameTests, APairWhoseMaterialCannotBeRenamedKeepsItsName)
{
#ifndef _WIN32
    GTEST_SKIP() << "holds a file open to make its rename fail; an open file does not stop a rename on this platform";
#else
    const std::filesystem::path shader = WriteSurfacePair("Rock");
    RenameAssetCommand command(PlanAssetRename(shader, "Stone"), /*assets=*/nullptr, {});
    {
        const std::ifstream held(m_Dir / "Rock.material", std::ios::binary);
        ASSERT_TRUE(held.is_open());
        command.Do();
    }
    EXPECT_TRUE(std::filesystem::exists(shader));
    EXPECT_FALSE(std::filesystem::exists(m_Dir / "Stone.glsl"));
    EXPECT_NE(ReadAll(m_Dir / "Rock.material").find("\"surfaceShader\": \"Rock.glsl\""), std::string::npos);
    EXPECT_TRUE(TestStubs::LastSceneViewNotice().starts_with("\"Rock.material\" was not renamed to \"Stone.material\""))
        << TestStubs::LastSceneViewNotice();
#endif
}

// The pair renames atomically: refusing only the companion after the primary
// succeeded would leave a renamed shader whose material still sits at the old
// stem with a broken surfaceShader reference. When only the COMPANION's
// destination is occupied, the whole rename is refused and every file stays put.
TEST_F(AssetRenameTests, PairRenameWithAnOccupiedCompanionDestinationRefusesWhole)
{
    const std::filesystem::path shader = WriteSurfacePair("Rock");
    // Stone.glsl is free; only the companion's destination is taken.
    Write("Stone.material", "{\n  \"materialName\": \"Occupant\"\n}\n");

    UndoRedoService history;
    history.Execute(std::make_unique<RenameAssetCommand>(PlanAssetRename(shader, "Stone"), /*assets=*/nullptr,
                                                         std::function<void(const std::filesystem::path&)>()));

    EXPECT_EQ(history.GetUndoCount(), 0u) << "a rename that did nothing left an undo step";
    EXPECT_TRUE(std::filesystem::exists(m_Dir / "Rock.glsl")) << "the primary must not half-apply";
    EXPECT_FALSE(std::filesystem::exists(m_Dir / "Stone.glsl"));
    EXPECT_TRUE(std::filesystem::exists(m_Dir / "Rock.material"));
    EXPECT_NE(ReadAll(m_Dir / "Stone.material").find("\"materialName\": \"Occupant\""), std::string::npos)
        << "the occupying file must survive";
    EXPECT_NE(ReadAll(m_Dir / "Rock.material").find("\"surfaceShader\": \"Rock.glsl\""), std::string::npos)
        << "the pair must keep referencing each other";
}

TEST_F(AssetRenameTests, CommandOnAMaterialAloneLeavesOtherFilesUntouched)
{
    const std::filesystem::path shader = WriteSurfacePair("Rock");
    RenameAssetCommand command(PlanAssetRename(m_Dir / "Rock.material", "Stone"), nullptr, {});
    command.Do();
    EXPECT_TRUE(std::filesystem::exists(m_Dir / "Stone.material"));
    EXPECT_TRUE(std::filesystem::exists(shader));
    EXPECT_FALSE(std::filesystem::exists(m_Dir / "Stone.glsl"));
    // The material keeps pointing at the shader it had; only its own name follows.
    const std::string text = ReadAll(m_Dir / "Stone.material");
    EXPECT_NE(text.find("\"surfaceShader\": \"Rock.glsl\""), std::string::npos) << text;
    EXPECT_NE(text.find("\"materialName\": \"Stone\""), std::string::npos) << text;
}

TEST_F(AssetRenameRegistryTests, ResolvesARelativePlanPathToTheRegistryAbsoluteForm)
{
    const std::filesystem::path onDisk = WriteMaterial("NewSurface.material");
    RegisterProjectSource();

    GameEngine::AssetMetadata metadata;
    ASSERT_TRUE(m_Assets->GetRegistry().TryGetAssetMetadata(onDisk, metadata));
    ASSERT_TRUE(metadata.Path.OnDisk().is_absolute());

    EXPECT_EQ(ResolveRegistryAssetPath(m_Assets.get(), "NewSurface.material"), metadata.Path.OnDisk());
    EXPECT_EQ(ResolveRegistryAssetPath(m_Assets.get(), onDisk), metadata.Path.OnDisk());

    // Anything the registry cannot resolve passes through unchanged.
    EXPECT_EQ(ResolveRegistryAssetPath(m_Assets.get(), "NotRegistered.material"),
              std::filesystem::path("NotRegistered.material"));
    EXPECT_EQ(ResolveRegistryAssetPath(nullptr, "NewSurface.material"),
              std::filesystem::path("NewSurface.material"));
    EXPECT_TRUE(ResolveRegistryAssetPath(m_Assets.get(), {}).empty());
}

// The rename-purge defect shape: the compile lane keys shader-error entries by
// the registry's absolute metadata path, the rename plan holds the browser's
// project-relative path. The compare-time fold cannot re-base, so the raw plan
// path must NOT clear the entry (control arm) and the resolved form must.
TEST_F(AssetRenameRegistryTests, AbsoluteKeyedShaderErrorEntryIsPurgedViaTheResolvedPlanPath)
{
    const std::filesystem::path onDisk = WriteMaterial("NewSurface.material");
    RegisterProjectSource();

    GameEngine::AssetMetadata metadata;
    ASSERT_TRUE(m_Assets->GetRegistry().TryGetAssetMetadata(onDisk, metadata));

    GameEngine::Engine::Renderer::ShaderCompileErrorLog log;
    GameEngine::Engine::Renderer::ShaderCompileErrorLog::Entry entry;
    entry.MaterialName = "NewSurface";
    entry.SurfaceShaderPath = "NewSurface.glsl";
    entry.MaterialAssetPath = metadata.Path;
    entry.Errors = {"NewSurface.glsl:1: error: ';' expected"};
    log.ReportFailure(std::move(entry));

    // Control: the un-resolved relative plan path cannot match the absolute
    // key — the log has no project root to re-base against, by design.
    log.RemoveMaterialAsset("NewSurface.material");
    ASSERT_EQ(log.Count(), 1u);

    log.RemoveMaterialAsset(ResolveRegistryAssetPath(m_Assets.get(), "NewSurface.material"));
    EXPECT_EQ(log.Count(), 0u)
        << "the registry-resolved plan path must clear the absolute-keyed entry";
}

// A folder's whole name is what a rename edits: a dot in it is part of the name, not an
// extension to keep.
TEST_F(AssetRenameTests, AFolderRenameEditsTheWholeNameAndRefusesASiblingsName)
{
    const std::filesystem::path folder = m_Dir / "Props.old";
    std::filesystem::create_directories(folder);
    std::filesystem::create_directories(m_Dir / "Taken");

    EXPECT_EQ(PlanAssetRename(folder, "Props.v2").To, m_Dir / "Props.v2");

    const AssetRenameValidation clash = ValidateAssetRename("Taken", folder);
    EXPECT_FALSE(clash.Ok);
    EXPECT_EQ(clash.Reason, "'Taken' already exists here. Choose another name.");
    EXPECT_TRUE(ValidateAssetRename("Props.v2", folder).Ok);
}

TEST_F(AssetRenameTests, CommandRenamesAFolderWithItsContentsAndUndoRestoresIt)
{
    const std::filesystem::path folder = m_Dir / "Props";
    std::filesystem::create_directories(folder);
    {
        std::ofstream out(folder / "Rock.material", std::ios::binary);
        out << "{}\n";
    }

    RenameAssetCommand command(PlanAssetRename(folder, "Scenery"), nullptr, {});
    EXPECT_STREQ(command.GetName(), "Rename Folder");
    command.Do();
    EXPECT_FALSE(std::filesystem::exists(folder));
    EXPECT_TRUE(std::filesystem::exists(m_Dir / "Scenery" / "Rock.material"));

    command.Undo();
    EXPECT_TRUE(std::filesystem::exists(folder / "Rock.material"));
    EXPECT_FALSE(std::filesystem::exists(m_Dir / "Scenery"));
}

// A link and the folder that it points at are two items: neither takes the name of the other, and none takes the name
// of a link whose target is gone. A new name is free for a link.
TEST_F(AssetRenameTests, ALinkAndWhatItPointsAtDoNotTakeTheNamesOfEachOther)
{
    const std::filesystem::path folder = m_Dir / "Props";
    const std::filesystem::path link = m_Dir / "Shared";
    std::filesystem::create_directories(folder);
    ASSERT_TRUE(GameEngine::TestUtils::MakeFolderLink(link, folder));
    ASSERT_TRUE(GameEngine::TestUtils::MakeFolderLink(m_Dir / "Missing", m_Dir / "Gone"));

    EXPECT_FALSE(ValidateAssetRename("Props", link).Ok);
    EXPECT_FALSE(ValidateAssetRename("Shared", folder).Ok);
    EXPECT_FALSE(ValidateAssetRename("Missing", folder).Ok);
    EXPECT_TRUE(ValidateAssetRename("Shared", link).Ok) << "the same name";
    EXPECT_TRUE(ValidateAssetRename("Library", link).Ok);
}

TEST_F(AssetRenameTests, ARenameOfAFolderLinkLeavesTheFolder)
{
    const std::filesystem::path folder = m_Dir / "Props";
    std::filesystem::create_directories(folder);
    ASSERT_TRUE(GameEngine::TestUtils::MakeFolderLink(m_Dir / "Shared", folder));

    RenameAssetCommand command(PlanAssetRename(m_Dir / "Shared", "Library"), nullptr, {});
    EXPECT_STREQ(command.GetName(), "Rename Link");
    command.Do();
    EXPECT_EQ(GameEngine::TestUtils::LinkTargetOf(m_Dir / "Library"), folder);
    command.Undo();
    EXPECT_EQ(GameEngine::TestUtils::LinkTargetOf(m_Dir / "Shared"), folder);
    EXPECT_TRUE(std::filesystem::exists(folder));

    // A link whose target is gone is an item too.
    std::filesystem::remove(folder);
    RenameAssetCommand missing(PlanAssetRename(m_Dir / "Shared", "Library"), nullptr, {});
    EXPECT_EQ(missing.TryRedo(), ReplayResult::Written);
    EXPECT_EQ(GameEngine::TestUtils::LinkTargetOf(m_Dir / "Library"), folder);
}

// A copy into a folder takes what a link points at, so an edit of the copy leaves the original as it is. A move takes the
// link itself.
TEST_F(AssetRenameTests, ACopyIntoAFolderFollowsALinkAndAMoveKeepsIt)
{
    const std::filesystem::path folder = m_Dir / "Props";
    const std::filesystem::path stone = m_Dir / "Stone";
    const std::filesystem::path wood = m_Dir / "Wood";
    for (const std::filesystem::path& made : {folder, stone, wood})
        std::filesystem::create_directories(made);
    { std::ofstream(folder / "rock.txt") << "rock"; }
    const std::filesystem::path link = m_Dir / "Shared";
    ASSERT_TRUE(GameEngine::TestUtils::MakeFolderLink(link, folder));

    EXPECT_EQ(CopyAssetPathsInto(std::span(&link, 1), stone, /*assets=*/nullptr), std::vector{stone / "Shared"});
    EXPECT_FALSE(GameEngine::FileSystem::IsLink(stone / "Shared"));
    EXPECT_EQ(ReadAll(stone / "Shared" / "rock.txt"), "rock");

    RunAssetMoves(PlanAssetMoves(std::span(&link, 1), wood), /*assets=*/nullptr, /*undo=*/nullptr, {});
    EXPECT_EQ(GameEngine::TestUtils::LinkTargetOf(wood / "Shared"), folder);
    EXPECT_FALSE(std::filesystem::exists(std::filesystem::symlink_status(link)));
    EXPECT_EQ(ReadAll(folder / "rock.txt"), "rock");
}

// The rename of a link to a file never replaces the file, and writes nothing into it.
TEST_F(AssetRenameTests, ARenameOfALinkToAMaterialKeepsTheMaterial)
{
    const std::string text = "{\n  \"materialName\": \"Alias\"\n}\n";
    const std::filesystem::path material = Write("Rock.material", text);
    const std::filesystem::path link = m_Dir / "Alias.material";
    std::error_code linkError;
    std::filesystem::create_symlink(material, link, linkError);
    if (linkError)
        GTEST_SKIP() << GameEngine::TestUtils::kCannotMakeFileLink << linkError.message();

    RenameAssetCommand onto(PlanAssetRename(link, "Rock"), /*assets=*/nullptr, {});
    onto.Do();
    ASSERT_EQ(GameEngine::TestUtils::LinkTargetOf(link), material);
    ASSERT_EQ(ReadAll(material), text) << "the link replaced the material that it points at";

    RenameAssetCommand command(PlanAssetRename(link, "Stone"), /*assets=*/nullptr, {});
    command.Do();
    EXPECT_EQ(GameEngine::TestUtils::LinkTargetOf(m_Dir / "Stone.material"), material);
    EXPECT_EQ(ReadAll(material), text) << "the rename wrote the name of the link into the material";
    command.Undo();
    EXPECT_EQ(GameEngine::TestUtils::LinkTargetOf(link), material);
    EXPECT_EQ(ReadAll(material), text) << "the undo wrote into the material";
    command.Redo();
    EXPECT_EQ(ReadAll(material), text) << "the redo wrote the name of the link into the material";
}

// After a rename, a link to another material takes the place of the file. The undo renames the link and writes nothing
// into the other material, also when that one holds the very bytes that the rename left.
TEST_F(AssetRenameTests, AnUndoWritesNothingThroughALinkThatTookThePlaceOfTheMaterial)
{
    const std::filesystem::path material = Write("Rock.material", "{\n  \"materialName\": \"Rock\"\n}\n");
    const std::filesystem::path renamed = m_Dir / "Stone.material";
    RenameAssetCommand command(PlanAssetRename(material, "Stone"), /*assets=*/nullptr, {});
    command.Do();
    const std::string changed = ReadAll(renamed);
    const std::filesystem::path shared = Write("Shared.material", changed);
    std::filesystem::remove(renamed);
    std::error_code linkError;
    std::filesystem::create_symlink(shared, renamed, linkError);
    if (linkError)
        GTEST_SKIP() << GameEngine::TestUtils::kCannotMakeFileLink << linkError.message();

    command.Undo();
    EXPECT_EQ(GameEngine::TestUtils::LinkTargetOf(material), shared);
    EXPECT_EQ(ReadAll(shared), changed);
}

// The assets under a renamed folder keep their identity: each registration follows its file.
TEST_F(AssetRenameRegistryTests, AFolderRenameKeepsEachAssetsGuidAtItsNewPath)
{
    std::filesystem::create_directories(m_Dir / "Props");
    const std::filesystem::path onDisk = WriteMaterial("Props/NewSurface.material");
    RegisterProjectSource();
    const GameEngine::GUID guid = m_Assets->GetRegistry().GetAssetGUID(onDisk);
    ASSERT_FALSE(guid.IsNull());

    RenameAssetCommand command(PlanAssetRename(m_Dir / "Props", "Scenery"), m_Assets.get(), {});
    command.Do();

    GameEngine::AssetMetadata metadata;
    ASSERT_TRUE(m_Assets->GetRegistry().TryGetAssetMetadata(guid, metadata))
        << "the folder rename dropped the registration of an asset inside it";
    EXPECT_TRUE(std::filesystem::equivalent(metadata.Path, m_Dir / "Scenery" / "NewSurface.material"))
        << metadata.Path.OnDisk().string();

    command.Undo();
    ASSERT_TRUE(m_Assets->GetRegistry().TryGetAssetMetadata(guid, metadata));
    EXPECT_TRUE(std::filesystem::equivalent(metadata.Path, onDisk)) << metadata.Path.OnDisk().string();
}

// A folder link is one entry: what was used through it keeps its GUID and its name, and no other file of the target
// becomes an asset.
TEST_F(AssetRenameRegistryTests, ARenameOfAFolderLinkKeepsTheGuidOfWhatWasUsedThroughIt)
{
    const GameEngine::TestUtils::ScopedTempDir outside(MakeUniqueTempDirectory("asset_rename_link_target"));
    const std::filesystem::path used = std::filesystem::path("Sub") / "Used Rock.bin";
    std::filesystem::create_directories(outside.Path() / "Sub");
    std::ofstream(outside.Path() / used) << "used";
    std::ofstream(outside.Path() / "Other.bin") << "other";
    const std::filesystem::path link = m_Dir / "Shared";
    ASSERT_TRUE(GameEngine::TestUtils::MakeFolderLink(link, outside.Path()));
    RegisterProjectSource();
    GameEngine::AssetRegistry& registry = m_Assets->GetRegistry();
    ASSERT_TRUE(registry.RegisterAsset(link / used));
    const GameEngine::GUID guid = registry.GetAssetGUID(link / used);
    GameEngine::AssetMetadata before;
    ASSERT_TRUE(registry.TryGetAssetMetadata(guid, before));

    const std::filesystem::path renamed = m_Dir / "Library";
    RenameAssetCommand command(PlanAssetRename(link, "Library"), m_Assets.get(), {});
    command.Do();
    ASSERT_EQ(GameEngine::TestUtils::LinkTargetOf(renamed), outside.Path());
    EXPECT_EQ(registry.GetAssetGUID(renamed / used), guid);
    EXPECT_TRUE(registry.GetAssetGUID(renamed / "Other.bin").IsNull()) << "the rename read the files of the target";
    GameEngine::AssetMetadata after;
    ASSERT_TRUE(registry.TryGetAssetMetadata(guid, after));
    EXPECT_EQ(after.Name, before.Name) << "the asset took the folded name of its map path";

    command.Undo();
    EXPECT_EQ(registry.GetAssetGUID(link / used), guid);
    EXPECT_TRUE(registry.GetAssetGUID(link / "Other.bin").IsNull());
}

// A link in the folder is one entry of it: what was used through the link moves with the folder.
TEST_F(AssetRenameRegistryTests, ARenameOfAFolderKeepsTheGuidOfWhatWasUsedThroughALinkInIt)
{
    const GameEngine::TestUtils::ScopedTempDir outside(MakeUniqueTempDirectory("asset_rename_nested_link"));
    const std::filesystem::path used = std::filesystem::path("Shared") / "Used Rock.bin";
    std::ofstream(outside.Path() / "Used Rock.bin") << "used";
    std::filesystem::create_directories(m_Dir / "Env");
    ASSERT_TRUE(GameEngine::TestUtils::MakeFolderLink(m_Dir / "Env" / "Shared", outside.Path()));
    RegisterProjectSource();
    GameEngine::AssetRegistry& registry = m_Assets->GetRegistry();
    ASSERT_TRUE(registry.RegisterAsset(m_Dir / "Env" / used));
    const GameEngine::GUID guid = registry.GetAssetGUID(m_Dir / "Env" / used);

    RenameAssetCommand command(PlanAssetRename(m_Dir / "Env", "World"), m_Assets.get(), {});
    command.Do();
    EXPECT_EQ(registry.GetAssetGUID(m_Dir / "World" / used), guid);
    command.Undo();
    EXPECT_EQ(registry.GetAssetGUID(m_Dir / "Env" / used), guid);
}

// The path of the asset has the names of the links, not of the folders that they point at.
TEST_F(AssetRenameRegistryTests, ARenameOfAFolderLinkKeepsTheGuidOfWhatLiesBehindASecondLink)
{
    const GameEngine::TestUtils::ScopedTempDir outside(MakeUniqueTempDirectory("asset_rename_second_link"));
    const std::filesystem::path used = std::filesystem::path("Second") / "Used Rock.bin";
    std::filesystem::create_directories(outside.Path() / "Sub");
    std::ofstream(outside.Path() / "Sub" / "Used Rock.bin") << "used";
    ASSERT_TRUE(GameEngine::TestUtils::MakeFolderLink(outside.Path() / "Second", outside.Path() / "Sub"));
    ASSERT_TRUE(GameEngine::TestUtils::MakeFolderLink(m_Dir / "Shared", outside.Path()));
    RegisterProjectSource();
    GameEngine::AssetRegistry& registry = m_Assets->GetRegistry();
    ASSERT_TRUE(registry.RegisterAsset(m_Dir / "Shared" / used));
    const GameEngine::GUID guid = registry.GetAssetGUID(m_Dir / "Shared" / used);

    RenameAssetCommand command(PlanAssetRename(m_Dir / "Shared", "Library"), m_Assets.get(), {});
    command.Do();
    EXPECT_EQ(registry.GetAssetGUID(m_Dir / "Library" / used), guid);
}

// The target can be on a drive that is not there now.
TEST_F(AssetRenameRegistryTests, ARenameOfALinkWithoutItsTargetKeepsTheGuidOfWhatWasUsedThroughIt)
{
    const GameEngine::TestUtils::ScopedTempDir outside(MakeUniqueTempDirectory("asset_rename_missing_target"));
    std::filesystem::create_directories(outside.Path() / "Sub");
    std::ofstream(outside.Path() / "Sub" / "Used Rock.bin") << "used";
    ASSERT_TRUE(GameEngine::TestUtils::MakeFolderLink(m_Dir / "Shared", outside.Path() / "Sub"));
    RegisterProjectSource();
    GameEngine::AssetRegistry& registry = m_Assets->GetRegistry();
    ASSERT_TRUE(registry.RegisterAsset(m_Dir / "Shared" / "Used Rock.bin"));
    const GameEngine::GUID guid = registry.GetAssetGUID(m_Dir / "Shared" / "Used Rock.bin");
    std::filesystem::remove_all(outside.Path() / "Sub");

    RenameAssetCommand command(PlanAssetRename(m_Dir / "Shared", "Library"), m_Assets.get(), {});
    command.Do();
    EXPECT_EQ(registry.GetAssetGUID(m_Dir / "Library" / "Used Rock.bin"), guid);
}

// The command reports its own move, so a holder of the asset gets one change notice on a host
// with no file watcher too.
TEST_F(AssetRenameRegistryTests, AFileRenameKeepsItsGuidAndSendsOneChangeNotice)
{
    const std::filesystem::path onDisk = m_Dir / "Rock.bin";
    {
        std::ofstream out(onDisk, std::ios::binary);
        out << "payload";
    }
    RegisterProjectSource();
    const GameEngine::GUID guid = m_Assets->GetRegistry().GetAssetGUID(onDisk);
    ASSERT_FALSE(guid.IsNull());

    std::atomic<int> changes{0};
    const auto handle = m_Assets->GetEventDispatcher().AddCallback(
        [&changes, guid](const GameEngine::AssetEvent& event)
        {
            if (event.EventType == GameEngine::AssetEventType::AssetModified && event.AssetGuid == guid)
                changes.fetch_add(1, std::memory_order_acq_rel);
        });
    RenameAssetCommand command(PlanAssetRename(onDisk, "Stone"), m_Assets.get(), {});
    command.Do();
    m_Assets->GetEventDispatcher().RemoveCallback(handle);

    EXPECT_EQ(m_Assets->GetRegistry().GetAssetGUID(m_Dir / "Stone.bin"), guid) << "the rename did not keep the GUID";
    EXPECT_EQ(changes.load(std::memory_order_acquire), 1) << "a holder of the asset got other than one change notice";
}

// "Straße.bin" is a second file on the disk beside "Strasse.bin", but an asset has one file. A volume that ignores the
// letter case can take the two names for one file, and then the name is taken.
TEST_F(AssetRenameRegistryTests, ARenameToANameThatCountsAsTheNameOfAnotherAssetIsRefused)
{
    const std::filesystem::path used = m_Dir / "Strasse.bin";
    const std::filesystem::path file = m_Dir / "Rock.bin";
    for (const std::filesystem::path& path : {used, file})
        std::ofstream(path, std::ios::binary) << "payload";
    RegisterProjectSource();
    const GameEngine::GUID guid = m_Assets->GetRegistry().GetAssetGUID(file);

    const std::string sharpS = "Stra\xC3\x9F" "e";
    const bool isOneFile = std::filesystem::exists(m_Dir / GameEngine::PathFromUtf8(sharpS + ".bin"));
    const std::string reason = isOneFile ? "that name is taken" : "\"Strasse.bin\" counts as the same name";
    RenameAssetCommand command(PlanAssetRename(file, sharpS), m_Assets.get(), {});
    EXPECT_EQ(command.TryRedo(), ReplayResult::Refused);
    EXPECT_EQ(TestStubs::LastSceneViewNotice(),
              "\"Rock.bin\" was not renamed to \"" + sharpS +
                  ".bin\", because " + reason + ". Use the file manager of your system to move the file or folder that "
                  "has it to another folder, then rename again.");
    EXPECT_TRUE(std::filesystem::exists(file));
    EXPECT_EQ(m_Assets->GetRegistry().GetAssetGUID(file), guid);

    // Its own name in other letters is free.
    RenameAssetCommand own(PlanAssetRename(used, sharpS), m_Assets.get(), {});
    EXPECT_EQ(own.TryRedo(), ReplayResult::Written);
    EXPECT_TRUE(std::filesystem::exists(m_Dir / GameEngine::PathFromUtf8(sharpS + ".bin")));
}

// Another program takes the new name of the material after the shader was renamed. Its file stays, and the shader goes
// back.
TEST_F(AssetRenameRegistryTests, AFileThatTakesTheNameDuringTheRenameStays)
{
    const std::filesystem::path shader = m_Dir / "NewSurface.glsl";
    { std::ofstream(shader, std::ios::binary) << "void Surface() {}\n"; }
    const std::filesystem::path material = WriteMaterial("NewSurface.material");
    const std::filesystem::path taken = m_Dir / "Stone.material";
    RegisterProjectSource();
    const auto subscription = m_Assets->AssetsRenamed.Subscribe(
        [&taken](std::span<const GameEngine::AssetRename>)
        {
            if (!std::filesystem::exists(taken))
                std::ofstream(taken, std::ios::binary) << "another";
        });

    const AssetRenamePlan plan = PlanAssetRename(shader, "Stone");
    ASSERT_EQ(plan.CompanionTo, taken);
    RenameAssetCommand command(plan, m_Assets.get(), {});
    EXPECT_EQ(command.TryRedo(), ReplayResult::Refused);

    EXPECT_EQ(ReadAll(taken), "another");
    EXPECT_TRUE(std::filesystem::exists(material));
    EXPECT_TRUE(std::filesystem::exists(shader));
    EXPECT_FALSE(std::filesystem::exists(m_Dir / "Stone.glsl"));
    EXPECT_TRUE(TestStubs::LastSceneViewNotice().starts_with(
        "\"NewSurface.material\" was not renamed to \"Stone.material\", because that name is taken."))
        << TestStubs::LastSceneViewNotice();
}

// Another program makes a file at the new name while a copy in the Assets panel is on its way. Its file stays and is an
// asset of the project: the file watcher's report of it does not count during the copy.
TEST_F(AssetRenameRegistryTests, AFileThatComesDuringACopyStaysAndIsAnAsset)
{
    const std::filesystem::path rock = m_Dir / "Rock.bin";
    const std::filesystem::path copy = m_Dir / "Stone" / "Rock.bin";
    std::filesystem::create_directories(copy.parent_path());
    { std::ofstream(rock, std::ios::binary) << std::string(std::size_t{64} << 20, 'r'); }
    RegisterProjectSource();

    std::string& notice = TestStubs::LastSceneViewNotice();
    bool isMade = false;
    for (int attempt = 0; attempt < ActDuringCopy::kMostTries && !isMade; ++attempt)
    {
        m_Assets->UnregisterAssetPath(copy);
        std::filesystem::remove(copy);
        notice.clear();
        ActDuringCopy other(copy.parent_path(),
                            [&copy](const std::filesystem::path&) { return MakeNewFile(copy, "another"); });
        const std::vector<std::filesystem::path> copies =
            CopyAssetPathsInto(std::span(&rock, 1), copy.parent_path(), m_Assets.get());
        isMade = other.End();
        ASSERT_EQ(copies.empty(), isMade) << notice;
    }
    if (!isMade)
        GTEST_SKIP() << "the disk copies 64 MB before another thread sees the temporary file";
    EXPECT_EQ(ReadAll(copy), "another");
    EXPECT_FALSE(m_Assets->GetRegistry().GetAssetGUID(copy).IsNull());
    EXPECT_TRUE(notice.starts_with("\"Rock.bin\" was not copied: another program made 'Rock.bin' during the copy"))
        << notice;
}

// A drag of a file and a folder in the Assets panel, where another file has the file's name already. One undo takes the
// drag back, and the redo moves both again. Each asset keeps its GUID. The panel hears of each replay once.
TEST_F(AssetRenameRegistryTests, ADragOfSeveralAssetsIsOneUndoStep)
{
    const std::filesystem::path props = m_Dir / "Props";
    const std::filesystem::path stone = m_Dir / "Stone";
    std::filesystem::create_directories(props / "Set");
    std::filesystem::create_directories(stone);
    const std::filesystem::path rock = WriteMaterial("Props/Rock.material");
    const std::filesystem::path inner = WriteMaterial("Props/Set/Inner.material");
    WriteMaterial("Stone/Rock.material");
    RegisterProjectSource();
    const GameEngine::AssetRegistry& registry = m_Assets->GetRegistry();
    const GameEngine::GUID rockGuid = registry.GetAssetGUID(rock);
    const GameEngine::GUID innerGuid = registry.GetAssetGUID(inner);
    ASSERT_FALSE(rockGuid.IsNull() || innerGuid.IsNull());

    const std::vector<std::filesystem::path> from{rock, props / "Set"};
    const std::vector<std::filesystem::path> to{stone / "Rock (1).material", stone / "Set"};
    const auto expectAssetsAt = [&](const std::vector<std::filesystem::path>& paths)
    {
        EXPECT_EQ(registry.GetAssetGUID(paths[0]), rockGuid);
        EXPECT_EQ(registry.GetAssetGUID(paths[1] / "Inner.material"), innerGuid);
        EXPECT_TRUE(std::filesystem::exists(paths[0]));
        EXPECT_TRUE(std::filesystem::exists(paths[1] / "Inner.material"));
    };

    UndoRedoService undo;
    std::vector<std::vector<std::filesystem::path>> reports;
    RunAssetMoves(PlanAssetMoves(from, stone), m_Assets.get(), &undo,
                  [&reports](std::span<const std::filesystem::path> paths)
                  { reports.emplace_back(paths.begin(), paths.end()); });
    ASSERT_EQ(undo.GetUndoCount(), 1u);
    EXPECT_STREQ(NewestUndoStep(undo).GetName(), "Move 2 Assets");
    expectAssetsAt(to);

    undo.Undo();
    expectAssetsAt(from);
    EXPECT_FALSE(std::filesystem::exists(to[0]) || std::filesystem::exists(to[1]));
    undo.Redo();
    expectAssetsAt(to);
    EXPECT_EQ(reports, (std::vector<std::vector<std::filesystem::path>>{to, from, to}));
}

// The user makes a file and drags it to another folder. The first undo takes the drag back and keeps the file. The next
// one takes back the create.
TEST_F(AssetRenameRegistryTests, TheFirstUndoAfterADragOfANewFileKeepsTheFile)
{
    std::filesystem::create_directories(m_Dir / "Stone");
    const std::filesystem::path rock = WriteMaterial("Rock.material");
    const std::filesystem::path moved = m_Dir / "Stone" / "Rock.material";
    RegisterProjectSource();
    UndoRedoService undo;
    undo.CommitAlreadyApplied(std::make_unique<CreateAssetFileCommand>("Create Material", rock, m_Assets.get()));
    RunAssetMoves(PlanAssetMoves(std::span(&rock, 1), m_Dir / "Stone"), m_Assets.get(), &undo, {});
    ASSERT_TRUE(std::filesystem::exists(moved));

    undo.Undo();
    EXPECT_TRUE(std::filesystem::exists(rock));
    EXPECT_STREQ(undo.GetHistoryNodes().back().GetName(), "Move Asset");
    undo.Undo();
    EXPECT_FALSE(std::filesystem::exists(rock) || std::filesystem::exists(moved));
    undo.Redo();
    undo.Redo();
    EXPECT_TRUE(std::filesystem::exists(moved));
}

// Another file has taken the old name of one of two dragged files. The undo leaves both where the drag put them and
// says what to do. When the name is free, the next undo takes both back.
TEST_F(AssetRenameTests, TheUndoOfADragMovesAllFilesOrNone)
{
    const std::filesystem::path stone = m_Dir / "Stone";
    std::filesystem::create_directories(m_Dir / "Props");
    std::filesystem::create_directories(stone);
    const std::vector<std::filesystem::path> from{Write("Props/Rock.bin", "rock"), Write("Props/Tree.bin", "tree")};
    UndoRedoService undo;
    RunAssetMoves(PlanAssetMoves(from, stone), /*assets=*/nullptr, &undo, {});
    Write("Props/Rock.bin", "another");

    undo.Undo();
    EXPECT_EQ(TestStubs::LastSceneViewNotice(),
              "\"Rock.bin\" was not moved to \"Props\", because the name \"Rock.bin\" is taken there. Use the file "
              "manager of your system to move the file or folder that has it to another folder, then undo again.");
    EXPECT_EQ(ReadAll(stone / "Rock.bin"), "rock");
    EXPECT_EQ(ReadAll(stone / "Tree.bin"), "tree");
    EXPECT_EQ(ReadAll(from[0]), "another");
    EXPECT_FALSE(std::filesystem::exists(from[1]));

    ASSERT_TRUE(std::filesystem::remove(from[0]));
    undo.Undo();
    EXPECT_EQ(ReadAll(from[0]), "rock");
    EXPECT_EQ(ReadAll(from[1]), "tree");
}

// Another program has one of two dragged files open. Neither file moves, and none has a copy in the folder.
TEST_F(AssetRenameTests, ADragWithAFileThatDoesNotMoveMovesNone)
{
#ifndef _WIN32
    GTEST_SKIP() << "holds a file open to make its move fail; an open file does not stop a move on this platform";
#else
    const std::filesystem::path stone = m_Dir / "Stone";
    std::filesystem::create_directories(stone);
    const std::vector<std::filesystem::path> from{Write("Rock.bin", "rock"), Write("Tree.bin", "tree")};
    UndoRedoService undo;
    bool isReported = false;
    {
        const std::ifstream held(from[1], std::ios::binary);
        ASSERT_TRUE(held.is_open());
        RunAssetMoves(PlanAssetMoves(from, stone), /*assets=*/nullptr, &undo,
                      [&isReported](std::span<const std::filesystem::path>) { isReported = true; });
    }
    EXPECT_EQ(ReadAll(from[0]), "rock");
    EXPECT_EQ(ReadAll(from[1]), "tree");
    EXPECT_TRUE(std::filesystem::is_empty(stone));
    EXPECT_FALSE(isReported);
    EXPECT_EQ(undo.GetUndoCount(), 0u) << "a drag that moved nothing left an undo step";
    const std::string& notice = TestStubs::LastSceneViewNotice();
    EXPECT_TRUE(notice.starts_with("\"Tree.bin\" was not moved to \"Stone\", because the system does not move it ("))
        << notice;
    EXPECT_TRUE(notice.ends_with("then move it again.")) << notice;
#endif
}

// Windows renames no folder to another drive. The folder is copied and deleted then, and no undo takes that back.
TEST_F(AssetRenameTests, ADragOfAFolderToAnotherDriveIsNoUndoStep)
{
#ifndef _WIN32
    GTEST_SKIP() << "the network drives of Windows";
#else
    const std::filesystem::path stone = m_Dir / "Stone";
    std::filesystem::create_directories(m_Dir / "Props");
    std::filesystem::create_directories(stone);
    Write("Props/Rock.bin", "rock");
    const std::filesystem::path onNetwork = GameEngine::EditorTesting::NetworkPathOf(stone);
    if (onNetwork.empty())
        GTEST_SKIP() << "the user cannot open " << stone.root_name() << " as a share of this computer";

    UndoRedoService undo;
    std::vector<std::filesystem::path> moved;
    const std::filesystem::path props = m_Dir / "Props";
    RunAssetMoves(PlanAssetMoves(std::span(&props, 1), onNetwork), /*assets=*/nullptr, &undo,
                  [&moved](std::span<const std::filesystem::path> paths) { moved.assign(paths.begin(), paths.end()); });
    EXPECT_EQ(moved, std::vector<std::filesystem::path>{onNetwork / "Props"});
    EXPECT_EQ(ReadAll(stone / "Props" / "Rock.bin"), "rock");
    EXPECT_FALSE(std::filesystem::exists(props));
    EXPECT_FALSE(undo.CanUndo());
#endif
}

// A folder with a link to itself has no copy. The other files of the drop are copied, and one notice says why these are
// not.
TEST_F(AssetRenameTests, ADropThatCannotCopyAnItemSaysWhy)
{
    const std::filesystem::path stone = m_Dir / "Stone";
    std::filesystem::create_directories(stone);
    std::vector<std::filesystem::path> from;
    for (const char* name : {"Props", "Trees"})
    {
        from.push_back(m_Dir / name);
        std::filesystem::create_directories(from.back());
        ASSERT_TRUE(GameEngine::TestUtils::MakeFolderLink(from.back() / "Loop", from.back()));
    }
    from.push_back(Write("Rock.bin", "rock"));

    std::string& notice = TestStubs::LastSceneViewNotice();
    notice.clear();
    EXPECT_EQ(CopyAssetPathsInto(std::span(from).last(2), stone, /*assets=*/nullptr), std::vector{stone / "Rock.bin"});
    EXPECT_TRUE(notice.starts_with("\"Trees\" was not copied: ")) << notice;
    EXPECT_EQ(notice.find("The Log names"), std::string::npos) << notice;
    EXPECT_TRUE(CopyAssetPathsInto(std::span(from).first(2), stone, /*assets=*/nullptr).empty());
    EXPECT_TRUE(notice.starts_with("\"Props\" was not copied: ")) << notice;
    EXPECT_TRUE(notice.ends_with(" The Log names both paths that were not copied.")) << notice;
}

// Nothing can go into a folder link that leads to itself.
TEST_F(AssetRenameTests, ADropIntoAFolderThatTakesNothingSaysWhy)
{
    const std::filesystem::path circle = m_Dir / "Circle";
    ASSERT_TRUE(GameEngine::TestUtils::MakeFolderLink(circle, circle));
    const std::filesystem::path rock = Write("Rock.bin", "rock");

    std::string& notice = TestStubs::LastSceneViewNotice();
    notice.clear();
    EXPECT_TRUE(CopyAssetPathsInto(std::span(&rock, 1), circle, /*assets=*/nullptr).empty());
    EXPECT_TRUE(notice.starts_with("\"Rock.bin\" was not copied: ")) << notice;
#ifndef _WIN32
    // Windows calls each name in it free, and then refuses the copy.
    EXPECT_NE(notice.find("every name for it is taken, or the folder cannot be searched"), std::string::npos) << notice;
#endif
}

// A move to another drive is a copy and a delete. Another program holds a file of the folder, so the delete stops in
// the middle: the folder is whole again at its old place, the copy is gone, and the notice names the file.
TEST_F(AssetRenameTests, AFolderThatCannotLeaveItsDriveStaysWhole)
{
#ifndef _WIN32
    GTEST_SKIP() << "the network drives of Windows";
#else
    const std::filesystem::path stone = m_Dir / "Stone";
    const std::filesystem::path props = m_Dir / "Props";
    std::filesystem::create_directories(props);
    std::filesystem::create_directories(stone);
    const char* const names[]{"a_first.bin", "held.bin", "z_last.bin"};
    for (const char* name : names)
        Write((std::string("Props/") + name).c_str(), name);
    const std::filesystem::path onNetwork = GameEngine::EditorTesting::NetworkPathOf(stone);
    if (onNetwork.empty())
        GTEST_SKIP() << "the user cannot open " << stone.root_name() << " as a share of this computer";

    UndoRedoService undo;
    int moves = 0;
    std::string& notice = TestStubs::LastSceneViewNotice();
    notice.clear();
    {
        const GameEngine::TestUtils::ScopedFileRangeHold hold(props / "held.bin", 0);
        ASSERT_TRUE(hold.IsHeld());
        RunAssetMoves(PlanAssetMoves(std::span(&props, 1), onNetwork), /*assets=*/nullptr, &undo,
                      [&moves](std::span<const std::filesystem::path>) { ++moves; });
    }
    for (const char* name : names)
        EXPECT_EQ(ReadAll(props / name), name);
    EXPECT_FALSE(std::filesystem::exists(stone / "Props"));
    EXPECT_EQ(moves, 0);
    EXPECT_FALSE(undo.CanUndo());
    EXPECT_TRUE(notice.starts_with("\"Props\" was not moved: the system does not delete \"held.bin\" in its old "
                                   "folder ("))
        << notice;
    EXPECT_TRUE(notice.ends_with("then move it again.")) << notice;
#endif
}

// Two files of one drag have one name in two letter cases, and the folder has a file with a third name of the drag.
TEST_F(AssetRenameTests, ThePlanOfADragGivesEachFileAFreeName)
{
    const std::filesystem::path stone = m_Dir / "Stone";
    std::filesystem::create_directories(m_Dir / "Props");
    std::filesystem::create_directories(m_Dir / "Old");
    std::filesystem::create_directories(stone);
    Write("Stone/Tree.bin", "another");
    const std::vector<std::filesystem::path> from{Write("Props/Rock.bin", "rock"), Write("Old/rock.bin", "old rock"),
                                                  Write("Props/Tree.bin", "tree")};
    std::vector<std::filesystem::path> to;
    for (const AssetRenamePlan& move : PlanAssetMoves(from, stone))
        to.push_back(move.To.filename());
    EXPECT_EQ(to, (std::vector<std::filesystem::path>{"Rock.bin", "rock (1).bin", "Tree (1).bin"}));
}

// Another folder takes the new name between the plan and the move, for example while a question is open.
TEST_F(AssetRenameTests, AMoveToAnotherDriveDoesNotWriteOverANameThatWasTakenAfterThePlan)
{
#ifndef _WIN32
    GTEST_SKIP() << "the network drives of Windows";
#else
    const std::filesystem::path stone = m_Dir / "Stone";
    const std::filesystem::path props = m_Dir / "Props";
    std::filesystem::create_directories(props);
    std::filesystem::create_directories(stone);
    Write("Props/Rock.bin", "rock");
    const std::filesystem::path onNetwork = GameEngine::EditorTesting::NetworkPathOf(stone);
    if (onNetwork.empty())
        GTEST_SKIP() << "the user cannot open " << stone.root_name() << " as a share of this computer";

    std::vector<AssetRenamePlan> moves = PlanAssetMoves(std::span(&props, 1), onNetwork);
    std::filesystem::create_directories(stone / "Props");
    Write("Stone/Props/Rock.bin", "another");
    TestStubs::LastSceneViewNotice().clear();
    RunAssetMoves(std::move(moves), /*assets=*/nullptr, /*undo=*/nullptr, {});
    EXPECT_EQ(TestStubs::LastSceneViewNotice(),
              "\"Props\" was not moved: another item took its name in that folder. Move it again.");
    EXPECT_EQ(ReadAll(stone / "Props" / "Rock.bin"), "another");
    EXPECT_EQ(ReadAll(props / "Rock.bin"), "rock");
#endif
}

// A move to another drive is a copy and a delete. Another program makes a file in the new folder while the copy is on
// its way: its file stays, and the original stays whole.
TEST_F(AssetRenameTests, AFileThatComesDuringAMoveToAnotherDriveStays)
{
#ifndef _WIN32
    GTEST_SKIP() << "the network drives of Windows";
#else
    const std::filesystem::path stone = m_Dir / "Stone";
    const std::filesystem::path props = m_Dir / "Props";
    std::filesystem::create_directories(props);
    std::filesystem::create_directories(stone);
    const std::string bytes(std::size_t{64} << 20, 'r');
    Write("Props/Rock.bin", bytes);
    const std::filesystem::path onNetwork = GameEngine::EditorTesting::NetworkPathOf(stone);
    if (onNetwork.empty())
        GTEST_SKIP() << "the user cannot open " << stone.root_name() << " as a share of this computer";

    const std::filesystem::path rock = stone / "Props" / "Rock.bin";
    std::string& notice = TestStubs::LastSceneViewNotice();
    bool isMade = false;
    for (int move = 0; move < ActDuringCopy::kMostTries && !isMade; ++move)
    {
        notice.clear();
        ActDuringCopy other(stone, [&rock](const std::filesystem::path&) { return MakeNewFile(rock, "another"); });
        RunAssetMoves(PlanAssetMoves(std::span(&props, 1), onNetwork), /*assets=*/nullptr, /*undo=*/nullptr, {});
        isMade = other.End();
        if (!isMade)
            std::filesystem::rename(stone / "Props", props);
    }
    if (!isMade)
        GTEST_SKIP() << "the share copies 64 MB before another thread sees the temporary file";
    EXPECT_EQ(ReadAll(rock), "another");
    EXPECT_EQ(std::filesystem::file_size(props / "Rock.bin"), bytes.size());
    EXPECT_TRUE(notice.starts_with("\"Props\" was not moved: another program made 'Rock.bin' during the copy"))
        << notice;
#endif
}

// Another program saves a new file into a folder while the folder is on its way to another drive, and one into the new
// folder. The first one comes along, or the folder stays with it. The other one stays in both cases.
TEST_F(AssetRenameTests, AFileThatComesIntoAFolderDuringItsMoveToAnotherDriveIsNotLost)
{
#ifndef _WIN32
    GTEST_SKIP() << "the network drives of Windows";
#else
    const std::filesystem::path stone = m_Dir / "Stone";
    const std::filesystem::path props = m_Dir / "Props";
    std::filesystem::create_directories(props);
    std::filesystem::create_directories(stone);
    Write("Props/Rock.bin", std::string(std::size_t{64} << 20, 'r'));
    const std::filesystem::path onNetwork = GameEngine::EditorTesting::NetworkPathOf(stone);
    if (onNetwork.empty())
        GTEST_SKIP() << "the user cannot open " << stone.root_name() << " as a share of this computer";

    const std::filesystem::path late = props / "Late.bin";
    const std::filesystem::path own = stone / "Props" / "Own.bin";
    std::string& notice = TestStubs::LastSceneViewNotice();
    bool isMade = false;
    for (int move = 0; move < ActDuringCopy::kMostTries && !isMade; ++move)
    {
        notice.clear();
        ActDuringCopy other(stone, [&late, &own](const std::filesystem::path&)
                            { return MakeNewFile(own, "own") && MakeNewFile(late, "late"); });
        RunAssetMoves(PlanAssetMoves(std::span(&props, 1), onNetwork), /*assets=*/nullptr, /*undo=*/nullptr, {});
        isMade = other.End();
        if (!isMade)
            std::filesystem::rename(stone / "Props", props);
    }
    if (!isMade)
        GTEST_SKIP() << "the share copies 64 MB before another thread sees the temporary file";
    EXPECT_EQ(ReadAll(own), "own");
    if (!std::filesystem::exists(props))
    {
        EXPECT_EQ(ReadAll(stone / "Props" / "Late.bin"), "late");
        return;
    }
    EXPECT_EQ(ReadAll(late), "late");
    EXPECT_TRUE(std::filesystem::exists(props / "Rock.bin"));
    EXPECT_FALSE(std::filesystem::exists(stone / "Props" / "Rock.bin")) << "the copy stays";
    EXPECT_TRUE(notice.starts_with("\"Props\" was not moved: its copy had no whole \"Late.bin\".")) << notice;
#endif
}

// F2 renames a folder in the folder tree; the folder's context menu offers the same.
TEST(AssetFolderMenu, AFoldersMenuOffersRenameAboveDelete)
{
    GameEngine::ContextMenuBuilder builder;
    GameEngine::AddDirectoryEditItems(builder);
    EditorTesting::RecordingContextMenu menu;
    builder.Build(&menu);

    EXPECT_EQ(menu.CommandOf("Rename"), GameEngine::kDirectoryCmdRename) << "the folder's menu has no Rename";
    EXPECT_EQ(menu.CommandOf("Delete"), GameEngine::kDirectoryCmdDelete);
    ASSERT_EQ(menu.Rows.size(), 2u);
    EXPECT_EQ(menu.Rows.front().Title, "Rename");
}

namespace {

// The Assets views reuse pooled rows and cells on a scroll. The folder tree's title is a child of
// its row, the list's Name label sits in a cell of its row and the grid's title is a child of its
// cell. Two such rows; the first one shows the entry being renamed.
class AssetRenameRowBoundTests : public ::testing::Test
{
protected:
    void Build(bool titleInCell)
    {
        auto root = std::make_unique<GameEngine::UIElement>();
        root->SetFocusable(true);
        m_View = root.get();
        GameEngine::Label* unused = nullptr;
        m_Row = AddRow(*root, titleInCell, m_Title);
        m_OtherRow = AddRow(*root, titleInCell, unused);
        if (!m_Fixture.Build(std::move(root)))
            GTEST_SKIP() << m_Fixture.Diagnostic;
    }

    // Opens the rename of `renamed` in the first row, binds the rows as a scroll does, and
    // expects the field to stay while its row shows `renamed` and to end once it shows `other`.
    void ExpectTheFieldEndsWhenItsRowShowsAnotherEntry(const std::filesystem::path& renamed,
                                                       const std::filesystem::path& other, const char* fieldClass)
    {
        m_Rename.Begin(m_Title, m_View, renamed, fieldClass, nullptr, nullptr, {});
        Frame();
        ASSERT_NE(Field(), nullptr) << "the rename did not open; the test is vacuous";

        m_Rename.OnRowBound(*m_OtherRow, other);
        m_Rename.OnRowBound(*m_Row, renamed);
        Frame();
        EXPECT_NE(Field(), nullptr) << "binding the row to the entry it renames closed the field";

        m_Rename.OnRowBound(*m_Row, other);
        Frame();
        EXPECT_EQ(Field(), nullptr) << "the field stayed on a row that shows another entry";
        const auto display = m_Title->Style().Get(GameEngine::Style::Display);
        EXPECT_FALSE(display.has_value() && *display == GameEngine::DisplayMode::None) << "the title did not come back";
    }

private:
    static GameEngine::UIElement* AddRow(GameEngine::UIElement& view, bool titleInCell, GameEngine::Label*& title)
    {
        auto row = std::make_unique<GameEngine::UIElement>();
        GameEngine::UIElement* rowRaw = row.get();
        GameEngine::UIElement* host = rowRaw;
        if (titleInCell)
        {
            auto cell = std::make_unique<GameEngine::UIElement>();
            host = cell.get();
            row->AddChild(std::move(cell));
        }
        auto label = std::make_unique<GameEngine::Label>();
        label->SetText("Rock");
        title = label.get();
        host->AddChild(std::move(label));
        view.AddChild(std::move(row));
        return rowRaw;
    }

    GameEngine::UIElement* Field() { return InspectorLayoutTesting::FindByClass(m_Row, "inline-rename-field"); }
    void Frame() { m_Fixture.Ui->Update(1.0f / 60.0f, /*interactive=*/true); }

    InspectorLayoutTesting::InspectorLayoutFixture m_Fixture;
    GameEngine::AssetRenameController m_Rename;
    GameEngine::UIElement* m_View = nullptr;
    GameEngine::UIElement* m_Row = nullptr;
    GameEngine::UIElement* m_OtherRow = nullptr;
    GameEngine::Label* m_Title = nullptr;
};

} // namespace

TEST_F(AssetRenameRowBoundTests, AFolderTreeRenameEndsWhenItsRowShowsAnotherFolder)
{
    Build(/*titleInCell=*/false);
    if (IsSkipped())
        return;
    ExpectTheFieldEndsWhenItsRowShowsAnotherEntry("Assets/Props", "Assets/Rocks", "tree-rename-field");
}

TEST_F(AssetRenameRowBoundTests, AListRenameEndsWhenItsRowShowsAnotherAsset)
{
    Build(/*titleInCell=*/true);
    if (IsSkipped())
        return;
    ExpectTheFieldEndsWhenItsRowShowsAnotherEntry("Assets/Rock.png", "Assets/Moss.png", nullptr);
}

TEST_F(AssetRenameRowBoundTests, AGridRenameEndsWhenItsCellShowsAnotherAsset)
{
    Build(/*titleInCell=*/false);
    if (IsSkipped())
        return;
    ExpectTheFieldEndsWhenItsRowShowsAnotherEntry("Assets/Rock.png", "Assets/Moss.png", "grid-rename-field");
}
