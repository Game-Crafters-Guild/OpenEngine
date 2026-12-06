// The default ignore rules every asset root and every native source walk share
// (AssetIgnoreRules::CreateDefault): the directory-name and name-prefix rules
// that keep a build tree's own sources out of the scan, the digest and the
// compile.

#include "AssetCore/AssetIgnoreRules.h"

#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <system_error>

using GameEngine::AssetIgnoreRules;
using GameEngine::TestUtils::MakeUniqueTempDirectory;
using GameEngine::TestUtils::ScopedTempDir;
namespace fs = std::filesystem;

TEST(AssetIgnoreRules, DefaultsSkipBuildTreesByDirectoryNameAndByNamePrefix)
{
    const AssetIgnoreRules rules = AssetIgnoreRules::CreateDefault();
    const fs::path root = fs::temp_directory_path();

    // Recursion is cut at the directory: a CMake build tree's own sources
    // (CMakeCXXCompilerId.cpp defines main) and a build tree named after its
    // configuration ("cmake-build-debug") are never entered.
    EXPECT_TRUE(rules.ShouldIgnoreDirectory(root / "CMakeFiles", root));
    EXPECT_TRUE(rules.ShouldIgnoreDirectory(root / "Tools" / "cmake-build-debug", root));
    EXPECT_TRUE(rules.ShouldIgnoreDirectory(root / "Tools" / "CMAKE-BUILD-Release", root));
    // The name prefix ends in the dash: a directory that merely starts with the
    // word is ordinary.
    EXPECT_FALSE(rules.ShouldIgnoreDirectory(root / "Tools" / "cmake-builder", root));
    EXPECT_FALSE(rules.ShouldIgnoreDirectory(root / "Source", root));

    // The same segments seen from a file's root-relative path.
    EXPECT_TRUE(rules.ShouldIgnoreCanonicalRelativePath(
        "Tools/CMakeFiles/4.0.0/CompilerIdCXX/CMakeCXXCompilerId.cpp"));
    EXPECT_TRUE(rules.ShouldIgnoreCanonicalRelativePath("Tools/cmake-build-debug/Widen.gen.cpp"));
    EXPECT_FALSE(rules.ShouldIgnoreCanonicalRelativePath("Tools/cmake-builder/Tool.cpp"));
    EXPECT_FALSE(rules.ShouldIgnoreCanonicalRelativePath("Source/Widen.cpp"));
}

// A terrain's page caches (<ProjectRoot>/.Cache/TerrainPages/*.gepage) share the extension of the
// authored height layer (AssetType::TerrainHeightLayer): the scan never enters .Cache, so only the
// layer beside a scene is an asset.
TEST(AssetIgnoreRules, DefaultsSkipTheDerivedCacheFolderSoAPageCacheIsNeverAnAsset)
{
    const AssetIgnoreRules rules = AssetIgnoreRules::CreateDefault();
    const fs::path root = fs::temp_directory_path();

    EXPECT_TRUE(rules.ShouldIgnoreDirectory(root / ".Cache", root));
    EXPECT_TRUE(rules.ShouldIgnoreCanonicalRelativePath(".Cache/TerrainPages/0123456789abcdef.gepage"));
    EXPECT_FALSE(rules.ShouldIgnoreCanonicalRelativePath("Scenes/World_Zones/layer.gepage"));
}

// A game names content folders "Generated", "Library" or "build". The tool output names
// apply directly under the root, and deeper only to a folder that holds a tool marker.
TEST(AssetIgnoreRules, ToolOutputNamesApplyAtTheRootOrWithAMarker)
{
    const ScopedTempDir temp(MakeUniqueTempDirectory("ge_ignore_rules_tool_output"));
    const fs::path root = temp.Path() / "Assets";
    fs::create_directories(root / "World" / "Generated");
    fs::create_directories(root / "Tools" / "build");
    const AssetIgnoreRules rules = AssetIgnoreRules::CreateDefault();

    EXPECT_FALSE(rules.ShouldIgnoreDirectory(root / "World" / "Generated", root));
    EXPECT_FALSE(rules.ShouldIgnoreCanonicalRelativePath("World/Generated/Height.r32"));
    EXPECT_FALSE(rules.FindIgnoredFolder("World/Generated/Height.r32", root).has_value());
    EXPECT_FALSE(rules.ShouldIgnoreDirectory(root / "Tools" / "build", root));

    EXPECT_TRUE(rules.ShouldIgnoreDirectory(root / "build", root));
    EXPECT_TRUE(rules.ShouldIgnoreCanonicalRelativePath("build/x.png"));
    const auto rootBuild = rules.FindIgnoredFolder("build/x.png", root);
    ASSERT_TRUE(rootBuild.has_value());
    EXPECT_EQ(rootBuild->Folder, root / "build");

    std::ofstream(root / "Tools" / "build" / "CMakeCache.txt") << "CMAKE_HOME_DIRECTORY:INTERNAL=x\n";
    EXPECT_TRUE(rules.ShouldIgnoreDirectory(root / "Tools" / "build", root));
    const auto markedBuild = rules.FindIgnoredFolder("Tools/build/x.png", root);
    ASSERT_TRUE(markedBuild.has_value());
    EXPECT_EQ(markedBuild->Folder, root / "Tools/build");
    EXPECT_NE(markedBuild->Reason.find("CMakeCache.txt"), std::string::npos) << markedBuild->Reason;
}

TEST(AssetIgnoreRules, SignatureCoversDirectoryNamePrefixes)
{
    // The warm-start snapshot keys on the signature: a rule set that ignores
    // more directories must not read as the same rule set.
    AssetIgnoreRules rules = AssetIgnoreRules::CreateDefault();
    const uint64_t withDefaults = rules.Signature();
    rules.ignoredDirNamePrefixesLower.clear();
    EXPECT_NE(rules.Signature(), withDefaults);
}

TEST(AssetIgnoreRules, SignatureCoversToolOutputMarkers)
{
    // A marker file name decides which deep tool output folders are ignored.
    AssetIgnoreRules rules = AssetIgnoreRules::CreateDefault();
    const uint64_t withDefaults = rules.Signature();
    rules.toolOutputMarkerFileNames.pop_back();
    EXPECT_NE(rules.Signature(), withDefaults);
}

TEST(AssetIgnoreRules, SignatureKeepsTheValueThatSnapshotsHold)
{
    // A snapshot saved by an earlier build holds the signature: these values are FNV-1a 64 of
    // each rule's kind byte, its bytes and a zero byte, in the order that Signature reads them.
    EXPECT_EQ(AssetIgnoreRules{}.Signature(), 667124315221780531ull);

    AssetIgnoreRules dirName;
    dirName.ignoredDirNamesLower.insert("x");
    EXPECT_EQ(dirName.Signature(), 15991097557490676613ull);
    AssetIgnoreRules fileName;
    fileName.ignoredFileNamesLower.insert("x");
    EXPECT_EQ(fileName.Signature(), 17746802007421387567ull);
    AssetIgnoreRules extension;
    extension.ignoredExtensionsLower.insert("x");
    EXPECT_EQ(extension.Signature(), 15024899471937164642ull);
    AssetIgnoreRules toolOutputName;
    toolOutputName.toolOutputDirNamesLower.Insert("x");
    EXPECT_EQ(toolOutputName.Signature(), 12018913742813848501ull);
    AssetIgnoreRules marker;
    marker.toolOutputMarkerFileNames.push_back("x");
    EXPECT_EQ(marker.Signature(), 3869808391599198874ull);
    AssetIgnoreRules prefix;
    prefix.ignoredPrefixesLower.push_back("x");
    EXPECT_EQ(prefix.Signature(), 8905695751885593779ull);
    AssetIgnoreRules namePrefix;
    namePrefix.ignoredDirNamePrefixesLower.push_back("x");
    EXPECT_EQ(namePrefix.Signature(), 12117303241481303299ull);

    // One rule in each kind pins the order in which Signature reads the kinds.
    AssetIgnoreRules everyKind = dirName;
    everyKind.ignoredFileNamesLower.insert("x");
    everyKind.ignoredExtensionsLower.insert("x");
    everyKind.toolOutputDirNamesLower.Insert("x");
    everyKind.toolOutputMarkerFileNames.push_back("x");
    everyKind.ignoredPrefixesLower.push_back("x");
    everyKind.ignoredDirNamePrefixesLower.push_back("x");
    EXPECT_EQ(everyKind.Signature(), 4466876521100225567ull);

    // Bytes over 127 go in unsigned, and a set is read in unsigned byte order.
    AssetIgnoreRules notAscii;
    notAscii.ignoredPrefixesLower.push_back("kr\xC3\xA4uter/");
    EXPECT_EQ(notAscii.Signature(), 2941486402351916454ull);
    AssetIgnoreRules sortedNotAscii;
    sortedNotAscii.ignoredDirNamesLower = {"z", "\xC3\xA4"};
    EXPECT_EQ(sortedNotAscii.Signature(), 8613308460181324474ull);
}

TEST(AssetIgnoreRules, SignatureSeparatesWhereOneRuleEndsAndTheNextBegins)
{
    AssetIgnoreRules prefixesAbC;
    prefixesAbC.ignoredPrefixesLower = {"ab", "c"};
    AssetIgnoreRules prefixesABc;
    prefixesABc.ignoredPrefixesLower = {"a", "bc"};
    EXPECT_EQ(prefixesAbC.Signature(), 9797656555830981431ull);
    EXPECT_EQ(prefixesABc.Signature(), 5553629522674616147ull);

    AssetIgnoreRules dirNamesAbC;
    dirNamesAbC.ignoredDirNamesLower = {"ab", "c"};
    AssetIgnoreRules dirNamesABc;
    dirNamesABc.ignoredDirNamesLower = {"a", "bc"};
    EXPECT_EQ(dirNamesAbC.Signature(), 14245307897597699133ull);
    EXPECT_EQ(dirNamesABc.Signature(), 1170573500564967517ull);
}

TEST(AssetIgnoreRules, PrefixRulesMatchAPathUnderADirectoryLinkAsTheWalkSpellsIt)
{
    // A path under the root keeps the spelling of the walk. A directory link
    // under the root does not move its entries out of the root.
    const ScopedTempDir temp(MakeUniqueTempDirectory("ge_ignore_rules_link"));
    const fs::path root = temp.Path() / "Assets";
    fs::create_directories(root);
    fs::create_directories(temp.Path() / "Outside");
    std::error_code ec;
    fs::create_directory_symlink(temp.Path() / "Outside", root / "Generated", ec);
    if (ec)
        GTEST_SKIP() << "directory symlink not supported: " << ec.message();

    AssetIgnoreRules rules = AssetIgnoreRules::CreateDefault();
    rules.ignoredPrefixesLower.push_back("generated/");
    EXPECT_TRUE(rules.ShouldIgnoreFile(root / "Generated" / "Mesh.fbx", root));
    EXPECT_TRUE(rules.ShouldIgnoreDirectory(root / "Generated" / "Lods", root));
    EXPECT_FALSE(rules.ShouldIgnoreFile(root / "Source" / "Mesh.fbx", root));
}

TEST(AssetIgnoreRules, PrefixRulesMatchAFolderWhoseNameIsNotAscii)
{
    // The walk compares the root-relative path as UTF-8, as the rules hold it. U+00E4 is in
    // code page 1252, so a conversion through that code page gives other bytes.
    const fs::path root = fs::temp_directory_path() / "Assets";
    const fs::path folder = GameEngine::PathFromUtf8("Kr\xC3\xA4uter");
    AssetIgnoreRules rules = AssetIgnoreRules::CreateDefault();
    rules.ignoredPrefixesLower.push_back("kr\xC3\xA4uter/");
    EXPECT_TRUE(rules.ShouldIgnoreFile(root / folder / "Mesh.fbx", root));
    EXPECT_TRUE(rules.ShouldIgnoreDirectory(root / folder / "Lods", root));
    EXPECT_FALSE(rules.ShouldIgnoreFile(root / "Source" / "Mesh.fbx", root));
}
