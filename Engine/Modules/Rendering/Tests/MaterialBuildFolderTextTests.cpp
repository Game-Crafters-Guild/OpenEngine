// A material builds when its project, its packages and its shader cache are in a folder whose name has
// letters outside the system code page. On Windows such a name has no code-page text, so every path of the
// build stays a path, and the text for a key, a log line or the compiler is UTF-8.

#include <gtest/gtest.h>

#include "Rendering/Core/Device.h"
#include "Rendering/Materials/MaterialBuildService.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/Shader/ShaderPropertyTable.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "TestTempDir.h"
#include "TestUtils.h"
#include "Types/Fnv1a.h"
#include "Types/FormatNumber.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{
namespace fs = std::filesystem;

// Greek and Hebrew letters: no code page holds both.
constexpr std::string_view kFolderOutsideTheCodePage = "Proj-\xCE\xA9\xD7\x90";
// A folder of the package's helper include with letters of both scripts, and one in ASCII.
constexpr std::string_view kHelperFolderOutsideTheCodePage = "\xCE\xB4\xD7\x91";
constexpr std::string_view kAsciiHelperFolder = "tint";

void WriteTextFile(const fs::path& path, std::string_view contents)
{
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << contents;
}

// The folders of the project, of its package and of its shader cache.
struct TreeFolders
{
    fs::path Project;
    fs::path Package;
    fs::path Cache;
};

// The package and the shader cache in their usual places under `projectFolder`.
TreeFolders FoldersUnder(const fs::path& projectFolder)
{
    return {projectFolder, projectFolder / "Packages" / "tint", projectFolder / ".Cache" / "Shaders"};
}

// A project with a material folder, a surface in its shader root, a package whose shader root holds the
// surface's helper include in `helperFolder`, and a shader cache, in `folders`.
struct ProjectTree
{
    fs::path MaterialDir;
    fs::path Surface;
    fs::path Helper;
    MaterialBuildContext Context;
};

ProjectTree MakeProject(const TreeFolders& folders, std::string_view helperFolder, std::string_view surfaceBody)
{
    ProjectTree tree;
    const fs::path shaderRoot = folders.Project / "Assets" / "Shaders";
    const fs::path packageShaders = folders.Package / "Assets" / "Shaders";
    tree.MaterialDir = folders.Project / "Assets" / "Materials";
    tree.Surface = shaderRoot / "Surfaces" / "folder_text_surface.glsl";
    tree.Helper = packageShaders / PathFromUtf8(helperFolder) / "tint.glsl";
    fs::create_directories(tree.MaterialDir);
    WriteTextFile(tree.Helper, "vec3 FolderTextTint() { return vec3(0.5, 0.25, 1.0); }\n");
    WriteTextFile(tree.Surface, "#include \"" + std::string(helperFolder) + "/tint.glsl\"\n" + std::string(surfaceBody));

    tree.Context.AdapterShaderDir = Rendering::Tests::GetAdapterShaderDir();
    tree.Context.ProjectRoots = {shaderRoot};
    tree.Context.PackageShaderDirs = {packageShaders};
    tree.Context.CacheRoot = folders.Cache;
    return tree;
}

constexpr std::string_view kDeclaredSurface =
    "// @property float strength default=1 range=0,2\n"
    "SurfaceOutput EvaluateSurface(SurfaceInput sIn)\n"
    "{\n"
    "    SurfaceOutput o = DefaultSurfaceOutput();\n"
    "    o.baseColor = FolderTextTint() * Props.strength;\n"
    "    return o;\n"
    "}\n";

MaterialBuildResult BuildSurfaceMaterial(const ProjectTree& tree)
{
    MaterialDocument doc{};
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/folder_text_surface.glsl";
    return BuildMaterialToShaderPackage(doc, tree.MaterialDir / "folder_text.material", "folder_text", tree.Context,
                                        ShaderSourceKind::SpirV, MaterialKeyword::Instanced);
}

bool ReadsFile(const MaterialBuildResult& result, const fs::path& file)
{
    return std::ranges::any_of(result.includeClosurePaths, [&file](const fs::path& path)
                               { return path.lexically_normal() == file.lexically_normal(); });
}

std::string JoinErrors(const std::vector<std::string>& errors)
{
    std::string all;
    for (const std::string& error : errors)
        all += error + "\n";
    return all;
}
} // namespace

TEST(MaterialBuildFolderText, AMaterialBuildsAndIsServedFromAFolderWithLettersOutsideTheCodePage)
{
    const TestUtils::ScopedTempDir temp(TestUtils::MakeUniqueTempDirectory("ge_folder_text"));
    const ProjectTree tree = MakeProject(FoldersUnder(temp.Path() / PathFromUtf8(kFolderOutsideTheCodePage)),
                                         kHelperFolderOutsideTheCodePage, kDeclaredSurface);

    const MaterialBuildResult built = BuildSurfaceMaterial(tree);
    ASSERT_TRUE(built.success) << JoinErrors(built.errors);
    ASSERT_NE(built.package, nullptr);
    EXPECT_FALSE(built.package->stageBytes.at("fs").empty());
    EXPECT_TRUE(fs::exists(built.generatedShaderPkgPath)) << PathToUtf8(built.generatedShaderPkgPath);
    EXPECT_FALSE(built.generatedShaderPkgPath.lexically_relative(tree.Context.CacheRoot).empty());
    EXPECT_TRUE(ReadsFile(built, tree.Surface)) << "the surface is not in the include closure";
    EXPECT_TRUE(ReadsFile(built, tree.Helper)) << "the helper is not in the include closure";
    const std::vector<ShaderProperty>& properties = built.package->meta.DeclaredProperties;
    const auto strength =
        std::ranges::find_if(properties, [](const ShaderProperty& property) { return property.Name == "strength"; });
    ASSERT_NE(strength, properties.end()) << "the surface's declared property is missing";
    EXPECT_EQ(strength->SourceFile, "Surfaces/folder_text_surface.glsl");

    const MaterialBuildResult served = BuildSurfaceMaterial(tree);
    ASSERT_TRUE(served.success) << JoinErrors(served.errors);
    EXPECT_EQ(served.generatedShaderPkgPath, built.generatedShaderPkgPath) << "the second build is not a cache hit";
}

TEST(MaterialBuildFolderText, ACompileErrorThereNamesTheDumpedSource)
{
    const TestUtils::ScopedTempDir temp(TestUtils::MakeUniqueTempDirectory("ge_folder_text"));
    const ProjectTree tree = MakeProject(FoldersUnder(temp.Path() / PathFromUtf8(kFolderOutsideTheCodePage)),
                                         kAsciiHelperFolder,
                                         "SurfaceOutput EvaluateSurface(SurfaceInput sIn)\n"
                                         "{\n"
                                         "    float broken = ;\n"
                                         "}\n");

    const MaterialBuildResult built = BuildSurfaceMaterial(tree);
    ASSERT_FALSE(built.success);
    const std::string errors = JoinErrors(built.errors);
    EXPECT_EQ(errors.find("Material build exception"), std::string::npos) << errors;
    const std::string dumpLine = "Composed fs source dumped to: ";
    const auto dump = std::ranges::find_if(built.errors, [&dumpLine](const std::string& error)
                                           { return error.starts_with(dumpLine); });
    ASSERT_NE(dump, built.errors.end()) << errors;
    EXPECT_TRUE(fs::exists(PathFromUtf8(std::string_view(*dump).substr(dumpLine.size())))) << *dump;
}

// The folder name enters no compile input: the program compiled in an ASCII folder and in a folder with
// letters outside the code page is the same. The ASCII folder's fragment module hash is recorded in the
// test's XML, so two builds of the engine can be compared.
TEST(MaterialBuildFolderText, TheFolderNameDoesNotChangeTheCompiledProgram)
{
    const TestUtils::ScopedTempDir temp(TestUtils::MakeUniqueTempDirectory("ge_folder_text"));
    const MaterialBuildResult ascii =
        BuildSurfaceMaterial(MakeProject(FoldersUnder(temp.Path() / "Proj-ascii"), kAsciiHelperFolder, kDeclaredSurface));
    ASSERT_TRUE(ascii.success) << JoinErrors(ascii.errors);
    const std::vector<uint8_t>& asciiFragment = ascii.package->stageBytes.at("fs");
    ::testing::Test::RecordProperty("AsciiFolderFragmentModuleFnv1a64",
                                    FormatHex(Hashing::Fnv1a64(asciiFragment.data(), asciiFragment.size()), 16));

    const MaterialBuildResult other = BuildSurfaceMaterial(MakeProject(
        FoldersUnder(temp.Path() / PathFromUtf8(kFolderOutsideTheCodePage)), kAsciiHelperFolder, kDeclaredSurface));
    ASSERT_TRUE(other.success) << JoinErrors(other.errors);
    EXPECT_EQ(other.package->stageBytes.at("vs"), ascii.package->stageBytes.at("vs"));
    EXPECT_EQ(other.package->stageBytes.at("fs"), asciiFragment);
    EXPECT_EQ(other.generatedShaderPkgPath.parent_path().filename(),
              ascii.generatedShaderPkgPath.parent_path().filename())
        << "the program key holds the folder name";
}

// A package in a folder with letters outside the code page loads by its path, and a failed load names that path.
TEST(MaterialBuildFolderText, APackageInAFolderWithLettersOutsideTheCodePageLoadsByItsPath)
{
    const TestUtils::ScopedTempDir temp(TestUtils::MakeUniqueTempDirectory("ge_folder_text"));
    const fs::path folder = temp.Path() / PathFromUtf8(kFolderOutsideTheCodePage);
    const fs::path package = folder / "folder_text.shaderpkg";
    const std::vector<uint8_t> vertexBytes{1, 2, 3, 4};
    std::string error;
    ASSERT_TRUE(SaveShaderPkg(package, ShaderMeta{}, {{"vs", vertexBytes}}, std::nullopt, &error)) << error;

    ShaderPackage loaded{};
    ASSERT_TRUE(LoadShaderPkgFile(package, ShaderSourceKind::SpirV, loaded, &error)) << error;
    EXPECT_EQ(loaded.stageBytes.at("vs"), vertexBytes);

    EXPECT_FALSE(LoadShaderPkgFile(folder / "missing.shaderpkg", ShaderSourceKind::SpirV, loaded, &error));
    EXPECT_NE(error.find(PathToUtf8(folder)), std::string::npos) << error;
}

// Only the package is in a folder with letters outside the code page: the material builds and reads its helper there.
TEST(MaterialBuildFolderText, AMaterialBuildsWithOnlyItsPackageInAFolderWithLettersOutsideTheCodePage)
{
    const TestUtils::ScopedTempDir temp(TestUtils::MakeUniqueTempDirectory("ge_folder_text"));
    TreeFolders folders = FoldersUnder(temp.Path() / "Proj-ascii");
    folders.Package = temp.Path() / PathFromUtf8(kFolderOutsideTheCodePage) / "tint";
    const ProjectTree tree = MakeProject(folders, kAsciiHelperFolder, kDeclaredSurface);

    const MaterialBuildResult built = BuildSurfaceMaterial(tree);
    ASSERT_TRUE(built.success) << JoinErrors(built.errors);
    EXPECT_TRUE(ReadsFile(built, tree.Surface)) << "the surface is not in the include closure";
    EXPECT_TRUE(ReadsFile(built, tree.Helper)) << "the helper is not in the include closure";
}

// Only the shader cache is in a folder with letters outside the code page: the material builds into it.
TEST(MaterialBuildFolderText, AMaterialBuildsWithOnlyItsShaderCacheInAFolderWithLettersOutsideTheCodePage)
{
    const TestUtils::ScopedTempDir temp(TestUtils::MakeUniqueTempDirectory("ge_folder_text"));
    TreeFolders folders = FoldersUnder(temp.Path() / "Proj-ascii");
    folders.Cache = temp.Path() / PathFromUtf8(kFolderOutsideTheCodePage) / "Shaders";
    const ProjectTree tree = MakeProject(folders, kAsciiHelperFolder, kDeclaredSurface);

    const MaterialBuildResult built = BuildSurfaceMaterial(tree);
    ASSERT_TRUE(built.success) << JoinErrors(built.errors);
    EXPECT_TRUE(fs::exists(built.generatedShaderPkgPath)) << PathToUtf8(built.generatedShaderPkgPath);
    EXPECT_FALSE(RelativePathUnderRoot(built.generatedShaderPkgPath, folders.Cache).empty())
        << PathToUtf8(built.generatedShaderPkgPath) << " is not in the cache";
    EXPECT_TRUE(ReadsFile(built, tree.Surface)) << "the surface is not in the include closure";
    EXPECT_TRUE(ReadsFile(built, tree.Helper)) << "the helper is not in the include closure";
}
