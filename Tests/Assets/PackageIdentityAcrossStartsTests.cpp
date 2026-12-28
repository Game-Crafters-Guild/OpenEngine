// A package in the project's folder keeps the GUIDs of its files from one start to the next, also after a rename, a
// delete or a new version of the package. The GUIDs of a published package come from its manifest, those of another
// package from the paths of its files.
#include <gtest/gtest.h>

#include "PackageProject.h"

#include "AssetDatabase/AssetDbCache_Sqlite.h"
#include "AssetDatabase/AssetStore_TextJsonl.h"
#include "AssetDatabase/IAssetStore.h"
#include "Assets/Packages/PackagePublish.h"
#include "FileSystem/FileOpenRecorder.h"

#include <chrono>
#include <filesystem>
#include <map>
#include <regex>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::AssetDatabase;

using namespace GameEngine::PackageTests;

namespace
{
enum class PackageKind
{
    FromPaths,              // No manifest.
    Published,              // The GUIDs of the manifest come from the paths, as those of a package that was made here.
    PublishedFromElsewhere, // The files came from another folder, and the manifest keeps their first GUIDs.
};

std::string NameOf(const ::testing::TestParamInfo<PackageKind>& info)
{
    return info.param == PackageKind::FromPaths   ? "FromPaths"
           : info.param == PackageKind::Published ? "Published"
                                                  : "PublishedFromElsewhere";
}

// What a later start must give: the GUID leads to the file, and the file has the setting "scale". An empty scale is a
// file without it.
struct ExpectedFile
{
    GUID Guid;
    std::string Name;
    std::string Scale;
};

// A package with a rock, a tree and a file of the project, and what its later starts must give.
class PackageStarts : public PackageProject
{
  public:
    explicit PackageStarts(PackageKind kind)
        : m_IsPublished(kind != PackageKind::FromPaths)
    {
        if (kind == PackageKind::Published)
        {
            m_PublishedRock = AssetRegistry::DeriveGuidForSourcePath("town", "Rock.txt");
            m_PublishedTree = AssetRegistry::DeriveGuidForSourcePath("town", "Tree.txt");
        }
        WriteText(File("Rock.txt"), "a rock");
        WriteText(File("Tree.txt"), "a tree");
        WriteText(File("Own.txt"), "a file that the manifest does not name");
        if (m_IsPublished)
            WriteManifest({{m_PublishedRock, "Rock.txt"}, {m_PublishedTree, "Tree.txt"}});
    }

    // The names of the package's files that a start opens to read them, with the number of opens.
    std::map<std::string, uint64> FilesThatAStartReads()
    {
        FileOpenRecorder::Start();
        Start([](AssetRegistry&) {});
        std::map<std::string, uint64> opens;
        // The recorder has an entry for each spelling of a path.
        for (const RecordedFileOpen& file : FileOpenRecorder::Stop())
        {
            if (file.Path.ends_with(".txt"))
                opens[AssetPaths::FoldStorePathKey(PathToUtf8(PathFromUtf8(file.Path).filename()))] += file.Opens;
        }
        return opens;
    }

    // Opens the project, runs `body`, and leaves the table and the cache of the package as the disk has them at that
    // moment, as a crash does.
    template <typename Body>
    void StartAndCrash(Body&& body)
    {
        const fs::path table = Table();
        const fs::path cache = Cache();
        const fs::path atCrash = m_Temp.Path() / "AtCrash";
        fs::create_directories(atCrash);
        Start([&](AssetRegistry& registry) {
            body(registry);
            fs::copy_file(table, atCrash / "table");
            fs::copy(cache, atCrash / "cache", fs::copy_options::recursive);
        });
        fs::remove(table);
        fs::rename(atCrash / "table", table);
        fs::remove_all(cache);
        fs::rename(atCrash / "cache", cache);
    }

    // Two starts: the first one makes the rows, the second one has what the first one saved.
    void StartTwice()
    {
        Start([&](AssetRegistry& registry) {
            Rock = registry.GetAssetGUID(File("Rock.txt"));
            Tree = registry.GetAssetGUID(File("Tree.txt"));
            Own = registry.GetAssetGUID(File("Own.txt"));
        });
        Start([](AssetRegistry&) {});
        ASSERT_FALSE(Rock.IsNull() || Tree.IsNull() || Own.IsNull());
        if (m_IsPublished)
            ASSERT_TRUE(Rock == m_PublishedRock && Tree == m_PublishedTree);
    }

    // The file that a scene with `guid` in it gets: its name, or "" for a missing asset.
    std::string FileOf(const AssetRegistry& registry, const GUID& guid) const
    {
        for (const char* name :
             {"Rock.txt", "Stone.txt", "Tree.txt", "Oak.txt", "Own.txt", "Moss.txt", "Props/Rock.txt"})
        {
            if (IsFileOf(registry, guid, name))
                return name;
        }
        return {};
    }

    std::string ScaleOf(const AssetRegistry& registry, const std::string& name) const
    {
        std::string scale;
        return registry.TryGetMetaValue(File(name), "scale", scale) ? scale : std::string();
    }

    // Two more starts on this machine and one without its cache.
    template <typename Body>
    void ForEachLaterStart(Body&& body)
    {
        for (const char* start : {"the next start", "the start after it", "a start on another machine"})
        {
            SCOPED_TRACE(start);
            if (std::string_view(start) == "a start on another machine")
                fs::remove_all(Cache());
            Start(body);
        }
    }
    void ExpectFileInLaterStarts(const GUID& guid, const std::string& name)
    {
        ForEachLaterStart([&](AssetRegistry& registry) {
            EXPECT_EQ(FileOf(registry, guid), name);
            // A save writes what this gives.
            EXPECT_EQ(FileOf(registry, registry.ResolveGuid(guid)), name);
        });
    }
    void ExpectInLaterStarts(const std::vector<ExpectedFile>& files)
    {
        ForEachLaterStart([&](AssetRegistry& registry) {
            for (const ExpectedFile& file : files)
            {
                EXPECT_EQ(FileOf(registry, file.Guid), file.Name);
                EXPECT_EQ(ScaleOf(registry, file.Name), file.Scale) << file.Name;
            }
        });
    }

    GUID Rock;
    GUID Tree;
    GUID Own;

  private:
    GUID m_PublishedRock = GUID::Generate();
    GUID m_PublishedTree = GUID::Generate();
    bool m_IsPublished;
};

class PackageIdentityAcrossStarts : public ::testing::TestWithParam<PackageKind>
{
  protected:
    void SetUp() override { ASSERT_NO_FATAL_FAILURE(m_Package.StartTwice()); }

    PackageStarts m_Package{GetParam()};
};

// A person gave the rock the scale 2. Then a new version of a published package arrives: its manifest and its folder
// change together.
class PublishedPackageUpdate : public ::testing::TestWithParam<PackageKind>
{
  protected:
    void SetUp() override
    {
        ASSERT_NO_FATAL_FAILURE(m_Package.StartTwice());
        m_Package.Start([&](AssetRegistry& registry)
                        { ASSERT_TRUE(registry.SetMetaValue(m_Package.File("Rock.txt"), "scale", "2")); });
    }

    void RenameInTheEditor(const std::string& from, const std::string& to)
    {
        m_Package.Start([&](AssetRegistry& registry) { m_Package.Rename(registry, from, to); });
    }
    void DeleteInTheEditor(const std::string& name)
    {
        m_Package.Start([&](AssetRegistry& registry) { m_Package.Delete(registry, name); });
    }
    void GiveTheNamesOfEachOther(AssetRegistry& registry) const
    {
        m_Package.Rename(registry, "Rock.txt", "Stone.txt");
        m_Package.Rename(registry, "Tree.txt", "Rock.txt");
        m_Package.Rename(registry, "Stone.txt", "Tree.txt");
    }
    void GiveTheNamesOfEachOtherWhileTheEditorIsClosed() const
    {
        fs::rename(m_Package.File("Rock.txt"), m_Package.File("Stone.txt"));
        fs::rename(m_Package.File("Tree.txt"), m_Package.File("Rock.txt"));
        fs::rename(m_Package.File("Stone.txt"), m_Package.File("Tree.txt"));
    }
    // Each file gets another id, as in a copy of the project's folder.
    void CopyTheFiles(bool keepsTimes) const
    {
        for (const char* name : {"Rock.txt", "Tree.txt"})
        {
            const fs::path file = m_Package.File(name);
            const fs::path copy = m_Package.File("Copy");
            fs::copy_file(file, copy);
            fs::last_write_time(copy, fs::last_write_time(file) + std::chrono::seconds(keepsTimes ? 0 : 60));
            fs::remove(file);
            fs::rename(copy, file);
        }
    }
    void GiveTheNameOfTheDeletedTree(AssetRegistry& registry) const
    {
        m_Package.Delete(registry, "Tree.txt");
        m_Package.Rename(registry, "Rock.txt", "Tree.txt");
        m_Package.Save(registry, "Rock.txt", "a new rock of the person");
    }
    // What the two functions above gave stays in the later starts.
    void ExpectTheRockAtTheTree()
    {
        m_Package.ExpectInLaterStarts({{m_Package.Rock, "Tree.txt", "2"}});
        ExpectAnotherGuid("Rock.txt");
    }
    void ExpectTheNamesOfEachOther()
    {
        m_Package.ExpectInLaterStarts({{m_Package.Rock, "Tree.txt", "2"}, {m_Package.Tree, "Rock.txt", ""}});
    }
    // The file has a GUID, and the one of the rock leads to another file.
    void ExpectAnotherGuid(const std::string& name)
    {
        m_Package.Start([&](AssetRegistry& registry) {
            const GUID guid = registry.GetAssetGUID(m_Package.File(name));
            EXPECT_FALSE(guid.IsNull());
            EXPECT_NE(guid, m_Package.Rock);
            EXPECT_EQ(m_Package.ScaleOf(registry, name), "");
        });
    }

    PackageStarts m_Package{GetParam()};
    const GUID m_Moss = GUID::Generate();
};

// A person renames the rock of a package that has no manifest yet, and a start gives the file the GUID of its new path.
// Then the first manifest comes from an author who has the rock under its old name.
class FirstManifest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        ASSERT_NO_FATAL_FAILURE(m_Package.StartTwice());
        m_Package.Start([&](AssetRegistry& registry) {
            ASSERT_TRUE(registry.SetMetaValue(m_Package.File("Rock.txt"), "scale", "2"));
            ASSERT_TRUE(registry.RegisterSubassetDeriveKeys(m_Package.File("Rock.txt"), {kPart}));
        });
    }

    // Gives the file another name in the editor. Returns the GUID that a scene has for the rock when it is saved then.
    GUID RenameAndSave(const std::string& from, const std::string& to)
    {
        GUID saved;
        m_Package.Start([&](AssetRegistry& registry) {
            m_Package.Rename(registry, from, to);
            saved = registry.ResolveGuid(m_Package.Rock);
        });
        return saved;
    }
    // Without the cache a start reads each file, and a file gets the GUID of its path.
    void StartWithoutTheCache()
    {
        fs::remove_all(m_Package.Cache());
        m_Package.Start([](AssetRegistry&) {});
    }
    void TakeTheManifest() const
    {
        m_Package.WriteManifest({{m_Package.Rock, "Rock.txt"}, {m_Package.Tree, "Tree.txt"}});
    }
    // Each of these GUIDs and its part find the file, and a scene that is saved now gets the published one, which each
    // other computer has.
    void ExpectTheRockAt(const std::string& name, const std::vector<GUID>& guids)
    {
        m_Package.ForEachLaterStart([&](AssetRegistry& registry) {
            EXPECT_EQ(registry.GetAssetGUID(m_Package.File(name)), m_Package.Rock);
            EXPECT_EQ(m_Package.ScaleOf(registry, name), "2");
            for (const GUID& guid : guids)
            {
                EXPECT_EQ(registry.ResolveGuid(guid), m_Package.Rock);
                EXPECT_EQ(registry.ResolveGuid(GUID::Derive(guid, kPart)), GUID::Derive(m_Package.Rock, kPart));
            }
        });
    }

    static constexpr const char* kPart = "material:0";
    PackageStarts m_Package{PackageKind::FromPaths};
};
} // namespace

TEST_P(PackageIdentityAcrossStarts, ARenamedFileIsFoundByItsGuid)
{
    m_Package.Start([&](AssetRegistry& registry) {
        m_Package.Rename(registry, "Rock.txt", "Stone.txt");
        EXPECT_EQ(m_Package.FileOf(registry, m_Package.Rock), "Stone.txt");
    });
    m_Package.ExpectFileInLaterStarts(m_Package.Rock, "Stone.txt");
}

TEST_P(PackageIdentityAcrossStarts, ARenamedFileKeepsItsImportSettings)
{
    m_Package.Start([&](AssetRegistry& registry) {
        EXPECT_TRUE(registry.SetMetaValue(m_Package.File("Rock.txt"), "scale", "2"));
        m_Package.Rename(registry, "Rock.txt", "Stone.txt");
    });
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Stone.txt", "2"}});
}

// A program writes the new content into another file, deletes the old file and gives its name to the new one.
TEST_P(PackageIdentityAcrossStarts, AFileThatAProgramSavesThroughAnotherOneKeepsItsImportSettings)
{
    m_Package.Start([&](AssetRegistry& registry) {
        EXPECT_TRUE(registry.SetMetaValue(m_Package.File("Rock.txt"), "scale", "2"));
        m_Package.Save(registry, "Rock_new.txt", "a rock with more detail");
        m_Package.Delete(registry, "Rock.txt");
        m_Package.Rename(registry, "Rock_new.txt", "Rock.txt");
        EXPECT_EQ(m_Package.FileOf(registry, m_Package.Rock), "Rock.txt");
    });
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Rock.txt", "2"}});
}

TEST_P(PackageIdentityAcrossStarts, AFileThatIsRenamedWhileTheEditorIsClosedIsFoundByItsGuid)
{
    fs::rename(m_Package.File("Rock.txt"), m_Package.File("Stone.txt"));
    m_Package.ExpectFileInLaterStarts(m_Package.Rock, "Stone.txt");
}

// A rename changes the file first. The editor writes the table within about a second after it, and here it ends before
// that.
TEST_P(PackageIdentityAcrossStarts, AFileThatIsRenamedJustBeforeACrashIsFoundByItsGuid)
{
    m_Package.StartAndCrash([&](AssetRegistry& registry) { m_Package.Rename(registry, "Rock.txt", "Stone.txt"); });
    m_Package.ExpectFileInLaterStarts(m_Package.Rock, "Stone.txt");
}

// Version control writes a renamed file as a new one, so only its content shows that it is the same. The file has more
// bytes than the hash reads whole.
TEST_P(PackageIdentityAcrossStarts, ALargeFileThatVersionControlRenamesIsFoundByItsGuid)
{
    std::string text(size_t{300} * 1024, 'a');
    for (size_t i = 0; i < text.size(); ++i)
        text[i] = static_cast<char>('a' + (i * 31 + i / 251) % 26);
    WriteText(m_Package.File("Rock.txt"), text);
    m_Package.Start([](AssetRegistry&) {});
    m_Package.Start([](AssetRegistry&) {});

    WriteText(m_Package.File("Stone.txt"), text);
    fs::remove(m_Package.File("Rock.txt"));
    m_Package.ExpectFileInLaterStarts(m_Package.Rock, "Stone.txt");
}

TEST_P(PackageIdentityAcrossStarts, AFileThatGetsItsOldNameBackIsFoundByItsGuid)
{
    m_Package.Start([&](AssetRegistry& registry) { m_Package.Rename(registry, "Rock.txt", "Stone.txt"); });
    GUID ofStone;
    m_Package.Start([&](AssetRegistry& registry) { ofStone = registry.GetAssetGUID(m_Package.File("Stone.txt")); });
    m_Package.Start([&](AssetRegistry& registry) { m_Package.Rename(registry, "Stone.txt", "Rock.txt"); });
    m_Package.ExpectFileInLaterStarts(m_Package.Rock, "Rock.txt");
    m_Package.ExpectFileInLaterStarts(ofStone, "Rock.txt");
}

TEST_P(PackageIdentityAcrossStarts, ANewFileWithTheNameOfADeletedOneGetsItsGuid)
{
    m_Package.Start([&](AssetRegistry& registry) {
        m_Package.Delete(registry, "Rock.txt");
        EXPECT_EQ(m_Package.FileOf(registry, m_Package.Rock), "");
    });
    m_Package.Start([&](AssetRegistry& registry) { EXPECT_EQ(m_Package.FileOf(registry, m_Package.Rock), ""); });
    WriteText(m_Package.File("Rock.txt"), "another rock");
    m_Package.ExpectFileInLaterStarts(m_Package.Rock, "Rock.txt");
}

// The renamed file keeps what names it. A published one also keeps its GUID.
TEST_P(PackageIdentityAcrossStarts, AFileThatTakesTheNameOfADeletedOneIsFoundByItsOwnGuid)
{
    m_Package.Start([&](AssetRegistry& registry) {
        m_Package.Delete(registry, "Rock.txt");
        m_Package.Rename(registry, "Tree.txt", "Rock.txt");
        EXPECT_EQ(m_Package.FileOf(registry, m_Package.Tree), "Rock.txt");
    });
    m_Package.ExpectFileInLaterStarts(m_Package.Tree, "Rock.txt");
    if (GetParam() != PackageKind::FromPaths)
    {
        m_Package.Start([&](AssetRegistry& registry) {
            EXPECT_EQ(registry.GetAssetGUID(m_Package.File("Rock.txt")), m_Package.Tree);
        });
    }
}

// The manifest does not name this file, so its new path gives it the published GUID. Its own GUID leads there.
TEST_P(PackageIdentityAcrossStarts, AnUnpublishedFileThatTakesTheNameOfADeletedOneIsFoundByItsOwnGuid)
{
    m_Package.Start([&](AssetRegistry& registry) {
        m_Package.Delete(registry, "Rock.txt");
        m_Package.Rename(registry, "Own.txt", "Rock.txt");
        EXPECT_EQ(m_Package.FileOf(registry, m_Package.Own), "Rock.txt");
    });
    m_Package.ExpectFileInLaterStarts(m_Package.Own, "Rock.txt");
    m_Package.ExpectFileInLaterStarts(m_Package.Rock, "Rock.txt");
}

// A scene names a material of a model by the GUID that the model's GUID and the key of the material derive. A material
// has no row, so only the redirects say which model it is from.
TEST(PublishedPackage, ANewModelWithTheNameOfARenamedOneKeepsItsMaterials)
{
    PackageProject package;
    WriteText(package.File("Rock.txt"), "a rock");
    const GUID rock = AssetRegistry::DeriveGuidForSourcePath("town", "Rock.txt");
    const GUID material = GUID::Derive(rock, "material:0");
    package.Start([&](AssetRegistry& registry) {
        EXPECT_TRUE(registry.RegisterSubassetDeriveKeys(package.File("Rock.txt"), {"material:0"}));
        package.Rename(registry, "Rock.txt", "Stone.txt");
    });
    package.Start([&](AssetRegistry& registry) {
        EXPECT_TRUE(PublishPackageAssetManifest(registry, "town").Success);
        EXPECT_NE(registry.ResolveGuid(material), material) << "the publish leads the material to the renamed model";
    });
    package.Start([&](AssetRegistry& registry) {
        package.Save(registry, "Rock.txt", "another rock");
        EXPECT_TRUE(registry.RegisterSubassetDeriveKeys(package.File("Rock.txt"), {"material:0"}));
    });
    for (int start = 0; start < 2; ++start)
    {
        SCOPED_TRACE(start);
        package.Start([&](AssetRegistry& registry) {
            EXPECT_EQ(registry.GetAssetGUID(package.File("Rock.txt")), rock);
            EXPECT_EQ(registry.ResolveGuid(material), material);
        });
    }
}

// Another author's first manifest has the old name of a model that a person renamed while the editor was closed.
TEST(PublishedPackage, ARenamedModelKeepsItsMaterialsNextToThePublishedOne)
{
    PackageProject theirs;
    WriteText(theirs.File("Rock.txt"), "a rock");
    theirs.Start([&](AssetRegistry& registry) {
        EXPECT_TRUE(registry.RegisterSubassetDeriveKeys(theirs.File("Rock.txt"), {"material:0"}));
        EXPECT_TRUE(PublishPackageAssetManifest(registry, "town").Success);
    });

    PackageProject package;
    WriteText(package.File("Rock.txt"), "a rock");
    package.Start([](AssetRegistry&) {}); // The cache comes with the second start.
    package.Start([&](AssetRegistry& registry) {
        EXPECT_TRUE(registry.RegisterSubassetDeriveKeys(package.File("Rock.txt"), {"material:0"}));
    });
    fs::rename(package.File("Rock.txt"), package.File("Stone.txt"));
    const GUID rock = AssetRegistry::DeriveGuidForSourcePath("town", "Rock.txt");
    const GUID stone = AssetRegistry::DeriveGuidForSourcePath("town", "Stone.txt");
    package.Start([&](AssetRegistry& registry) {
        ASSERT_EQ(registry.GetAssetGUID(package.File("Stone.txt")), stone);
        ASSERT_EQ(registry.ResolveGuid(rock), stone) << "the start found no rename";
    });

    package.Bring("Rock.txt", "a rock");
    WriteText(package.File(".assetmanifest"), ReadText(theirs.File(".assetmanifest")));
    const GUID material = GUID::Derive(stone, "material:0");
    package.Start([&](AssetRegistry& registry) {
        EXPECT_EQ(registry.GetAssetGUID(package.File("Stone.txt")), stone);
        EXPECT_EQ(registry.ResolveGuid(material), material);
    });
}

// A person renames a file of a package that has no manifest yet, and then pulls the first one, which has the old name.
TEST(PublishedPackage, ARenameFromBeforeTheFirstManifestKeepsWhatScenesHave)
{
    PackageProject package;
    WriteText(package.File("Rock.txt"), "a rock");
    const GUID rock = AssetRegistry::DeriveGuidForSourcePath("town", "Rock.txt");
    GUID saved;
    package.Start([&](AssetRegistry& registry) {
        EXPECT_TRUE(registry.RegisterSubassetDeriveKeys(package.File("Rock.txt"), {"material:0"}));
        package.Rename(registry, "Rock.txt", "Stone.txt");
        saved = registry.ResolveGuid(rock);
    });
    EXPECT_NE(saved, rock);
    package.WriteManifest({{rock, "Rock.txt"}});
    const GUID part = GUID::Derive(rock, "material:0");
    for (int start = 0; start < 2; ++start)
    {
        SCOPED_TRACE(start);
        package.Start([&](AssetRegistry& registry) {
            EXPECT_EQ(registry.GetAssetGUID(package.File("Stone.txt")), rock);
            EXPECT_EQ(registry.ResolveGuid(rock), rock);
            EXPECT_EQ(registry.ResolveGuid(saved), rock);
            EXPECT_EQ(registry.ResolveGuid(part), part);
            EXPECT_EQ(registry.ResolveGuid(GUID::Derive(saved, "material:0")), part);
        });
    }
}

INSTANTIATE_TEST_SUITE_P(Packages, PackageIdentityAcrossStarts,
                         ::testing::Values(PackageKind::FromPaths, PackageKind::Published,
                                           PackageKind::PublishedFromElsewhere),
                         NameOf);

TEST_P(PublishedPackageUpdate, AFileThatTheNewVersionRenamesKeepsItsGuid)
{
    m_Package.RaiseVersion();
    fs::remove(m_Package.File("Rock.txt"));
    m_Package.Bring("Stone.txt", "the rock of the new version");
    m_Package.WriteManifest({{m_Package.Rock, "Stone.txt"}, {m_Package.Tree, "Tree.txt"}});
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Stone.txt", "2"}});
}

TEST_P(PublishedPackageUpdate, AFileWhoseOldNameTheNewVersionGivesToAnotherOneKeepsItsGuid)
{
    m_Package.RaiseVersion();
    m_Package.Bring("Stone.txt", "a rock");
    m_Package.Bring("Rock.txt", "moss");
    m_Package.WriteManifest({{m_Package.Rock, "Stone.txt"}, {m_Package.Tree, "Tree.txt"}, {m_Moss, "Rock.txt"}});
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Stone.txt", "2"}, {m_Moss, "Rock.txt", ""}});
}

TEST_P(PublishedPackageUpdate, TwoFilesThatChangeTheirNamesInTheNewVersionKeepTheirGuids)
{
    m_Package.RaiseVersion();
    m_Package.Bring("Rock.txt", "a tree");
    m_Package.Bring("Tree.txt", "a rock");
    m_Package.WriteManifest({{m_Package.Rock, "Tree.txt"}, {m_Package.Tree, "Rock.txt"}});
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Tree.txt", "2"}, {m_Package.Tree, "Rock.txt", ""}});
}

// Nothing but the manifest tells which of the two files is which.
TEST_P(PublishedPackageUpdate, TwoFilesWithOneContentThatTheNewVersionRenamesKeepTheirGuids)
{
    m_Package.Bring("Rock.txt", "one content");
    m_Package.Bring("Tree.txt", "one content");
    m_Package.Start([](AssetRegistry&) {});
    m_Package.RaiseVersion();
    fs::rename(m_Package.File("Rock.txt"), m_Package.File("Stone.txt"));
    fs::rename(m_Package.File("Tree.txt"), m_Package.File("Oak.txt"));
    m_Package.WriteManifest({{m_Package.Rock, "Oak.txt"}, {m_Package.Tree, "Stone.txt"}});
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Oak.txt", "2"}, {m_Package.Tree, "Stone.txt", ""}});
}

// The new version brings the file again under its old name. What names the file stays with the one of the person.
TEST_P(PublishedPackageUpdate, AFileThatAPersonRenamedStaysWithItsGuid)
{
    RenameInTheEditor("Rock.txt", "Stone.txt");
    m_Package.RaiseVersion();
    m_Package.Bring("Rock.txt", "the rock of the new version");
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Stone.txt", "2"}});
    ExpectAnotherGuid("Rock.txt");

    // The person deletes the renamed one, and the file of the new version takes its place.
    DeleteInTheEditor("Stone.txt");
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Rock.txt", "2"}});
}

TEST_P(PublishedPackageUpdate, AFileThatThePersonAndTheNewVersionRenameStaysWithThePerson)
{
    RenameInTheEditor("Rock.txt", "Stone.txt");
    m_Package.RaiseVersion();
    m_Package.Bring("Props/Rock.txt", "the rock of the new version");
    m_Package.WriteManifest({{m_Package.Rock, "Props/Rock.txt"}, {m_Package.Tree, "Tree.txt"}});
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Stone.txt", "2"}});
    ExpectAnotherGuid("Props/Rock.txt");

    // The old name is no name of the package any more, so it is the choice of the person too.
    RenameInTheEditor("Stone.txt", "Rock.txt");
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Rock.txt", "2"}});
    DeleteInTheEditor("Rock.txt");
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Props/Rock.txt", "2"}});
}

// The file of the person is gone then, and each file of the package has its own GUID.
TEST_P(PublishedPackageUpdate, AFileOfTheNewVersionAtTheNameThatAPersonGaveKeepsItsGuid)
{
    RenameInTheEditor("Rock.txt", "Stone.txt");
    m_Package.RaiseVersion();
    m_Package.Bring("Rock.txt", "the rock of the new version");
    m_Package.Bring("Stone.txt", "moss");
    m_Package.WriteManifest({{m_Package.Rock, "Rock.txt"}, {m_Package.Tree, "Tree.txt"}, {m_Moss, "Stone.txt"}});
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Rock.txt", "2"}, {m_Moss, "Stone.txt", ""}});
}

// The person gave the name of the tree to the rock. The new version writes over it, and the tree is the person's still.
TEST_P(PublishedPackageUpdate, AFileUnderTheNameOfAnotherRenamedOneGoesBackWhenTheNewVersionHasBoth)
{
    m_Package.Start([&](AssetRegistry& registry) {
        m_Package.Rename(registry, "Tree.txt", "Stone.txt");
        m_Package.Rename(registry, "Rock.txt", "Tree.txt");
    });
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Tree.txt", "2"}, {m_Package.Tree, "Stone.txt", ""}});
    m_Package.RaiseVersion();
    m_Package.Bring("Rock.txt", "the rock of the new version");
    m_Package.Bring("Tree.txt", "the tree of the new version");
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Rock.txt", "2"}, {m_Package.Tree, "Stone.txt", ""}});
}

TEST_P(PublishedPackageUpdate, AFileThatTookTheNameOfADeletedOneGoesBackWhenTheNewVersionHasBoth)
{
    m_Package.Start([&](AssetRegistry& registry) {
        m_Package.Delete(registry, "Rock.txt");
        m_Package.Rename(registry, "Tree.txt", "Rock.txt");
    });
    m_Package.RaiseVersion();
    m_Package.Bring("Rock.txt", "the rock of the new version");
    m_Package.Bring("Tree.txt", "the tree of the new version");
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Rock.txt", ""}, {m_Package.Tree, "Tree.txt", ""}});
}

TEST_P(PublishedPackageUpdate, TwoFilesWithTheNamesOfEachOtherGoBackWhenTheNewVersionHasBoth)
{
    m_Package.Start([&](AssetRegistry& registry) { GiveTheNamesOfEachOther(registry); });
    m_Package.RaiseVersion();
    m_Package.Bring("Rock.txt", "the rock of the new version");
    m_Package.Bring("Tree.txt", "the tree of the new version");
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Rock.txt", "2"}, {m_Package.Tree, "Tree.txt", ""}});
}

// The rock and the tree have one content, so the file at the tree looks like the renamed rock.
TEST_P(PublishedPackageUpdate, ThreeFilesWithTheNamesOfEachOtherGoBackWhenTheNewVersionHasAll)
{
    const auto bringAll = [&]
    {
        m_Package.Bring("Rock.txt", "one content");
        m_Package.Bring("Tree.txt", "one content");
        m_Package.Bring("Moss.txt", "moss");
    };
    bringAll();
    m_Package.WriteManifest({{m_Package.Rock, "Rock.txt"}, {m_Package.Tree, "Tree.txt"}, {m_Moss, "Moss.txt"}});
    m_Package.Start([](AssetRegistry&) {});
    m_Package.Start([&](AssetRegistry& registry) {
        m_Package.Rename(registry, "Moss.txt", "Stone.txt");
        m_Package.Rename(registry, "Tree.txt", "Moss.txt");
        m_Package.Rename(registry, "Rock.txt", "Tree.txt");
        m_Package.Rename(registry, "Stone.txt", "Rock.txt");
    });
    m_Package.RaiseVersion();
    bringAll();
    m_Package.ExpectInLaterStarts(
        {{m_Package.Rock, "Rock.txt", "2"}, {m_Package.Tree, "Tree.txt", ""}, {m_Moss, "Moss.txt", ""}});
}

TEST_P(PublishedPackageUpdate, AFileGoesBackWhenTheNewVersionGivesItTheContentOfAnotherFile)
{
    m_Package.Start([&](AssetRegistry& registry) {
        m_Package.Delete(registry, "Tree.txt");
        m_Package.Rename(registry, "Rock.txt", "Tree.txt");
    });
    m_Package.RaiseVersion();
    m_Package.Bring("Rock.txt", ReadText(m_Package.File("Own.txt")));
    m_Package.Bring("Tree.txt", "a tree");
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Rock.txt", "2"}, {m_Package.Tree, "Tree.txt", ""}});
}

// The renamed file stays, and its content is that of both files.
TEST_P(PublishedPackageUpdate, AFileStaysWhenTheNewVersionHasTheSameContentAtBothNames)
{
    m_Package.Bring("Rock.txt", "one content");
    m_Package.Bring("Tree.txt", "one content");
    m_Package.Start([&](AssetRegistry& registry) {
        m_Package.Delete(registry, "Tree.txt");
        m_Package.Rename(registry, "Rock.txt", "Tree.txt");
    });
    m_Package.RaiseVersion();
    m_Package.Bring("Rock.txt", "one content");
    m_Package.Bring("Tree.txt", "one content");
    ExpectTheRockAtTheTree();
}

// The two files take the names of each other in other letters, and the new version brings the published ones.
TEST_P(PublishedPackageUpdate, TwoFilesWithTheNamesOfEachOtherInOtherLettersGoBackWhenTheNewVersionHasBoth)
{
    m_Package.Start([&](AssetRegistry& registry) {
        m_Package.Rename(registry, "Rock.txt", "Stone.txt");
        m_Package.Rename(registry, "Tree.txt", "rock.txt");
        m_Package.Rename(registry, "Stone.txt", "tree.txt");
    });
    m_Package.RaiseVersion();
    fs::remove(m_Package.File("rock.txt"));
    fs::remove(m_Package.File("tree.txt"));
    m_Package.Bring("Rock.txt", "a rock");
    m_Package.Bring("Tree.txt", "a tree");
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Rock.txt", "2"}, {m_Package.Tree, "Tree.txt", ""}});
}

// A new version that leaves the two files as they are, as when a person raises the version of their own package.
TEST_P(PublishedPackageUpdate, TwoFilesWithTheNamesOfEachOtherStayWhenOnlyTheVersionIsNew)
{
    m_Package.Start([&](AssetRegistry& registry) { GiveTheNamesOfEachOther(registry); });
    m_Package.RaiseVersion();
    ExpectTheNamesOfEachOther();
}

// After the crash the last session of this computer is older than the new version and the names.
TEST_P(PublishedPackageUpdate, TwoFilesThatGetTheNamesOfEachOtherAfterTheUpdateStayAfterACrash)
{
    m_Package.RaiseVersion();
    m_Package.Bring("Rock.txt", "the rock of the new version");
    m_Package.Bring("Tree.txt", "the tree of the new version");
    m_Package.StartAndCrashAfterAWrite([&](AssetRegistry& registry) { GiveTheNamesOfEachOther(registry); });
    ExpectTheNamesOfEachOther();
}

// The number of the version and the manifest name a version. Nothing tells these files from an edit of the person.
TEST_P(PublishedPackageUpdate, FilesThatAreCopiedAgainAreNoNewVersion)
{
    m_Package.Start([&](AssetRegistry& registry) { GiveTheNamesOfEachOther(registry); });
    m_Package.Bring("Rock.txt", "a rock");
    m_Package.Bring("Tree.txt", "a tree");
    ExpectTheNamesOfEachOther();
}

// The tree has the name of the rock, and the renamed rock is gone after the update.
TEST_P(PublishedPackageUpdate, AFileWhoseNameAnotherRenamedOneHasGoesBackTogetherWithIt)
{
    m_Package.Start([&](AssetRegistry& registry) {
        m_Package.Rename(registry, "Rock.txt", "Stone.txt");
        m_Package.Rename(registry, "Tree.txt", "Rock.txt");
    });
    m_Package.RaiseVersion();
    fs::remove(m_Package.File("Stone.txt"));
    m_Package.Bring("Rock.txt", "the rock of the new version");
    m_Package.Bring("Tree.txt", "the tree of the new version");
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Rock.txt", "2"}, {m_Package.Tree, "Tree.txt", ""}});
}

TEST_P(PublishedPackageUpdate, AFileThatIsRenamedBeforeTheUpdateWhileTheEditorIsClosedStaysWithItsGuid)
{
    fs::rename(m_Package.File("Rock.txt"), m_Package.File("Stone.txt"));
    m_Package.RaiseVersion();
    m_Package.Bring("Props/Rock.txt", "a rock");
    m_Package.WriteManifest({{m_Package.Rock, "Props/Rock.txt"}, {m_Package.Tree, "Tree.txt"}});
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Stone.txt", "2"}});
    ExpectAnotherGuid("Props/Rock.txt");
}

TEST_P(PublishedPackageUpdate, AFileThatIsRenamedWhileTheEditorIsClosedLeavesItsNameToTheNewVersion)
{
    fs::rename(m_Package.File("Rock.txt"), m_Package.File("Stone.txt"));
    m_Package.RaiseVersion();
    m_Package.Bring("Rock.txt", "the rock of the new version");
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Stone.txt", "2"}});
    ExpectAnotherGuid("Rock.txt");
}

// The table of an editor that does not write the note, or one that came from another computer.
TEST_P(PublishedPackageUpdate, ARenameWithoutANoteStays)
{
    RenameInTheEditor("Rock.txt", "Stone.txt");
    std::string table = ReadText(m_Package.Table());
    const std::regex note("\"package\\.renamedFrom\":\"Rock\\.txt\",");
    ASSERT_TRUE(std::regex_search(table, note)) << table;
    WriteText(m_Package.Table(), std::regex_replace(table, note, ""));
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Stone.txt", "2"}});
    m_Package.RaiseVersion();
    m_Package.Bring("Rock.txt", "the rock of the new version");
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Stone.txt", "2"}});
}

TEST_P(PublishedPackageUpdate, APublishGivesTheFileItsNewName)
{
    m_Package.Start([&](AssetRegistry& registry) {
        m_Package.Rename(registry, "Rock.txt", "Stone.txt");
        EXPECT_TRUE(PublishPackageAssetManifest(registry, "town").Success);
    });
    EXPECT_EQ(ReadText(m_Package.File(".assetmanifest")).find("package.renamedFrom"), std::string::npos);
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Stone.txt", "2"}});
    AssetStore_TextJsonl table(nullptr);
    AssetRecord row;
    ASSERT_TRUE(table.LoadFromFile(m_Package.Table(), nullptr) && table.TryGetAsset(m_Package.Rock, row));
    EXPECT_FALSE(row.kv.contains(AssetRegistry::kRenamedFromKvKey));
}

// The table names the manifest from the publish on, so the start of a new clone takes the exchange of the names for the
// later one of the two.
TEST_P(PublishedPackageUpdate, TwoFilesThatGetTheNamesOfEachOtherAfterAPublishStayOnANewClone)
{
    m_Package.Start([&](AssetRegistry& registry) {
        ASSERT_TRUE(PublishPackageAssetManifest(registry, "town").Success);
        GiveTheNamesOfEachOther(registry);
    });
    fs::remove_all(m_Package.Cache());
    CopyTheFiles(/*keepsTimes=*/false);
    ExpectTheNamesOfEachOther();
}

// The author gives the package its new number in the open project, and then publishes.
TEST_P(PublishedPackageUpdate, APublishOfANewVersionIsNoUpdateForItsAuthor)
{
    m_Package.Start([&](AssetRegistry& registry) {
        m_Package.RaiseVersion();
        ASSERT_TRUE(PublishPackageAssetManifest(registry, "town").Success);
        GiveTheNamesOfEachOther(registry);
    });
    fs::remove_all(m_Package.Cache());
    CopyTheFiles(/*keepsTimes=*/false);
    ExpectTheNamesOfEachOther();
}

// No new version arrives in the tests from here on.
TEST_P(PublishedPackageUpdate, TwoFilesThatAPersonGivesTheNamesOfEachOtherKeepTheirGuids)
{
    m_Package.Start([&](AssetRegistry& registry) { GiveTheNamesOfEachOther(registry); });
    ExpectTheNamesOfEachOther();
}

TEST_P(PublishedPackageUpdate, TwoFilesThatGetTheNamesOfEachOtherWhileTheEditorIsClosedKeepTheirGuids)
{
    GiveTheNamesOfEachOtherWhileTheEditorIsClosed();
    ExpectTheNamesOfEachOther();
}

// The person also writes new content into one of them.
TEST_P(PublishedPackageUpdate, TwoFilesThatGetTheNamesOfEachOtherAndAnEditWhileTheEditorIsClosedKeepTheirGuids)
{
    GiveTheNamesOfEachOtherWhileTheEditorIsClosed();
    WriteText(m_Package.File("Tree.txt"), "a rock with more detail");
    ExpectTheNamesOfEachOther();
}

TEST_P(PublishedPackageUpdate, FilesOfACopiedFolderThatGetTheNamesOfEachOtherLaterKeepTheirGuids)
{
    for (const bool keepsTimes : {true, false})
    {
        SCOPED_TRACE(keepsTimes ? "the copy keeps the times" : "the copy has new times");
        CopyTheFiles(keepsTimes);
        m_Package.Start([](AssetRegistry&) {});
        GiveTheNamesOfEachOtherWhileTheEditorIsClosed();
        m_Package.Start([&](AssetRegistry& registry) {
            EXPECT_EQ(m_Package.FileOf(registry, m_Package.Rock), keepsTimes ? "Tree.txt" : "Rock.txt");
            EXPECT_EQ(m_Package.FileOf(registry, m_Package.Tree), keepsTimes ? "Rock.txt" : "Tree.txt");
        });
    }
}

// A copy tool, a sync service or version control wrote the files. Nothing tells a new name from a new content then.
TEST_P(PublishedPackageUpdate, TwoNewFilesWithTheContentsOfEachOtherKeepTheGuidsOfTheirNames)
{
    m_Package.Bring("Rock.txt", "a tree");
    m_Package.Bring("Tree.txt", "a rock");
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Rock.txt", "2"}, {m_Package.Tree, "Tree.txt", ""}});
}

TEST_P(PublishedPackageUpdate, AFileThatTakesTheNameOfARenamedOneWhileTheEditorIsClosedKeepsItsGuid)
{
    fs::rename(m_Package.File("Tree.txt"), m_Package.File("Stone.txt"));
    fs::rename(m_Package.File("Rock.txt"), m_Package.File("Tree.txt"));
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Tree.txt", "2"}, {m_Package.Tree, "Stone.txt", ""}});
}

// The start finds the file by its file id and asks the two rows in the order of the table, which comes from the GUIDs.
// So the tests are a pair with the names exchanged.
TEST_P(PublishedPackageUpdate, TheTreeKeepsItsGuidUnderTheNameOfARenamedRockThatIsDeleted)
{
    m_Package.Start([&](AssetRegistry& registry) { m_Package.Rename(registry, "Rock.txt", "Stone.txt"); });
    fs::remove(m_Package.File("Stone.txt"));
    fs::rename(m_Package.File("Tree.txt"), m_Package.File("Rock.txt"));
    m_Package.ExpectInLaterStarts({{m_Package.Tree, "Rock.txt", ""}});
}

TEST_P(PublishedPackageUpdate, TheRockKeepsItsGuidUnderTheNameOfARenamedTreeThatIsDeleted)
{
    m_Package.Start([&](AssetRegistry& registry) { m_Package.Rename(registry, "Tree.txt", "Oak.txt"); });
    fs::remove(m_Package.File("Oak.txt"));
    fs::rename(m_Package.File("Rock.txt"), m_Package.File("Tree.txt"));
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Tree.txt", "2"}});
}

// The way in which a person replaces a file. What names the tree shows the new content.
TEST_P(PublishedPackageUpdate, AFileThatAnotherOneReplacesWhileTheEditorIsClosedKeepsItsGuid)
{
    fs::remove(m_Package.File("Tree.txt"));
    fs::rename(m_Package.File("Rock.txt"), m_Package.File("Tree.txt"));
    m_Package.ExpectInLaterStarts({{m_Package.Tree, "Tree.txt", ""}});
}

TEST_P(PublishedPackageUpdate, AStartReadsOnlyTheFilesThatAreOtherOnesThanInTheLastSession)
{
    EXPECT_TRUE(m_Package.FilesThatAStartReads().empty());
    m_Package.Start([&](AssetRegistry& registry) { GiveTheNamesOfEachOther(registry); });
    EXPECT_TRUE(m_Package.FilesThatAStartReads().empty());
    m_Package.RaiseVersion();
    m_Package.Bring("Rock.txt", "a tree");
    // The merge compares the file, which has the size of the last one, and the scan saves it.
    EXPECT_EQ(m_Package.FilesThatAStartReads(),
              (std::map<std::string, uint64>{{AssetPaths::FoldStorePathKey("Rock.txt"), 2}}));
    EXPECT_TRUE(m_Package.FilesThatAStartReads().empty());
}

// A package can have thousands of files, and somebody copies the whole project folder.
TEST_P(PublishedPackageUpdate, AStartAfterACopyReadsAFileThatHasANewTimeOnce)
{
    CopyTheFiles(/*keepsTimes*/ true);
    EXPECT_TRUE(m_Package.FilesThatAStartReads().empty());
    CopyTheFiles(/*keepsTimes*/ false);
    EXPECT_EQ(m_Package.FilesThatAStartReads(),
              (std::map<std::string, uint64>{{AssetPaths::FoldStorePathKey("Rock.txt"), 1},
                                             {AssetPaths::FoldStorePathKey("Tree.txt"), 1}}));
    EXPECT_TRUE(m_Package.FilesThatAStartReads().empty());
}

// The rock takes the name of the deleted tree, and the person makes a new file under the name of the rock.
TEST_P(PublishedPackageUpdate, ANewFileOfAPersonLeavesTheRenamedOneItsGuid)
{
    m_Package.Start([&](AssetRegistry& registry) { GiveTheNameOfTheDeletedTree(registry); });
    ExpectTheRockAtTheTree();
}

// Another program writes new content into the renamed file while the editor is closed.
TEST_P(PublishedPackageUpdate, ARenamedFileThatAPersonEditsLaterKeepsItsGuid)
{
    m_Package.Start([&](AssetRegistry& registry) { GiveTheNameOfTheDeletedTree(registry); });
    m_Package.Bring("Tree.txt", "a rock with more detail");
    ExpectTheRockAtTheTree();
}

TEST_P(PublishedPackageUpdate, ARenamedFileThatAPersonEditsAfterTheUpdateKeepsItsGuid)
{
    m_Package.Start([&](AssetRegistry& registry) {
        m_Package.Delete(registry, "Tree.txt");
        m_Package.Rename(registry, "Rock.txt", "Tree.txt");
    });
    m_Package.RaiseVersion();
    m_Package.Bring("Rock.txt", "the rock of the new version");
    m_Package.Start([](AssetRegistry&) {});
    m_Package.Bring("Tree.txt", "a rock with more detail");
    ExpectTheRockAtTheTree();
}

TEST_P(PublishedPackageUpdate, AFileThatAProgramSavesWhileTheEditorIsClosedKeepsItsGuid)
{
    m_Package.Bring("Rock.txt", "a rock with more detail");
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Rock.txt", "2"}});

    // Another program keeps the old file.
    fs::rename(m_Package.File("Rock.txt"), m_Package.File("Rock.txt.bak"));
    WriteText(m_Package.File("Rock.txt"), "a rock with more moss");
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Rock.txt", "2"}});
}

// A file system can give a new file the id of a deleted one.
TEST_P(PublishedPackageUpdate, ANewFileWithTheFileIdOfAnOldOneDoesNotTakeItsGuid)
{
    fs::rename(m_Package.File("Rock.txt"), m_Package.File("Stone.txt"));
    WriteText(m_Package.File("Stone.txt"), "a stone that is no rock");
    m_Package.Bring("Rock.txt", "a rock with more detail");
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Rock.txt", "2"}});
}

// The late file has the file id of one that a person deleted before, so the id alone does not tell whose file it is.
TEST_P(PublishedPackageUpdate, ARenamedFileWithTheFileIdOfADeletedOneKeepsItsGuid)
{
    // The table has the row of the deleted file before that of the late one.
    GUID deleted;
    m_Package.Bring("Deleted.txt", "a tree");
    m_Package.Start([&](AssetRegistry& registry) { deleted = registry.GetAssetGUID(m_Package.File("Deleted.txt")); });
    GUID late;
    m_Package.Bring("Late.txt", "a tree");
    m_Package.Start([&](AssetRegistry& registry) { late = registry.GetAssetGUID(m_Package.File("Late.txt")); });
    const fs::path cacheFile = m_Package.CacheFile("AssetDbCache.sqlite");
    {
        // The table keeps the row of a deleted file only while another asset uses it.
        AssetDbCache_Sqlite cache;
        ASSERT_TRUE(cache.Open(cacheFile, nullptr));
        ASSERT_TRUE(cache.ReplaceDependencies(m_Package.Rock, std::vector<GUID>{deleted}, nullptr));
        cache.Close();
    }
    fs::remove(m_Package.File("Deleted.txt"));
    m_Package.Start([](AssetRegistry&) {});
    {
        AssetDbCache_Sqlite cache;
        IAssetDbCache::FileFingerprint file;
        IAssetDbCache::FileFingerprint before;
        ASSERT_TRUE(cache.Open(cacheFile, nullptr));
        ASSERT_TRUE(cache.TryGetFileFingerprint(late, file));
        ASSERT_TRUE(cache.TryGetFileFingerprint(deleted, before)) << "the row of the deleted file is gone";
        ASSERT_TRUE(cache.UpdateFileFingerprint(deleted, file.mtime - 1, file.size, file.contentHash, file.fileId,
                                                nullptr));
        cache.Close();
    }
    fs::rename(m_Package.File("Rock.txt"), m_Package.File("Stone.txt"));
    fs::rename(m_Package.File("Late.txt"), m_Package.File("Rock.txt"));
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Stone.txt", "2"}, {late, "Rock.txt", ""}});
}

// Two hard links have one file id. Both files give their names to other ones, and a person edits the one that is left.
// The first of the two in the table gets it, and the order of the table comes from the GUIDs.
TEST_P(PublishedPackageUpdate, OneOfTwoAssetsWithOneFileIdFollowsTheRenamedFile)
{
    m_Package.Bring("Moss.txt", "some moss");
    m_Package.Start([](AssetRegistry&) {});
    {
        AssetDbCache_Sqlite cache;
        IAssetDbCache::FileFingerprint rock;
        ASSERT_TRUE(cache.Open(m_Package.CacheFile("AssetDbCache.sqlite"), nullptr));
        ASSERT_TRUE(cache.TryGetFileFingerprint(m_Package.Rock, rock));
        ASSERT_TRUE(cache.UpdateFileFingerprint(m_Package.Tree, rock.mtime, rock.size, rock.contentHash, rock.fileId,
                                                nullptr));
        cache.Close();
    }
    fs::remove(m_Package.File("Tree.txt"));
    fs::rename(m_Package.File("Rock.txt"), m_Package.File("Stone.txt"));
    std::ofstream(m_Package.File("Stone.txt"), std::ios::binary | std::ios::app) << " with an edit";
    fs::rename(m_Package.File("Own.txt"), m_Package.File("Rock.txt"));
    fs::rename(m_Package.File("Moss.txt"), m_Package.File("Tree.txt"));
    m_Package.ForEachLaterStart([&](AssetRegistry& registry) {
        const std::string rock = m_Package.FileOf(registry, m_Package.Rock);
        const std::string tree = m_Package.FileOf(registry, m_Package.Tree);
        EXPECT_NE(rock, tree);
        EXPECT_TRUE(rock == "Stone.txt" || tree == "Stone.txt") << rock << " and " << tree;
    });
}

TEST_P(PublishedPackageUpdate, AFileThatTakesTheNameOfADeletedOneDoesNotTakeItsImportSettings)
{
    m_Package.Start([&](AssetRegistry& registry) {
        m_Package.Delete(registry, "Rock.txt");
        m_Package.Rename(registry, "Tree.txt", "Rock.txt");
        registry.ScanDirectory(m_Package.File(""));
    });
    m_Package.ExpectInLaterStarts({{m_Package.Tree, "Rock.txt", ""}});
}

TEST_P(PublishedPackageUpdate, AnUnpublishedFileKeepsItsImportSettingsUnderTheNameOfADeletedOne)
{
    m_Package.Start([&](AssetRegistry& registry) {
        EXPECT_TRUE(registry.SetMetaValue(m_Package.File("Own.txt"), "scale", "3"));
        m_Package.Delete(registry, "Rock.txt");
        m_Package.Rename(registry, "Own.txt", "Rock.txt");
    });
    m_Package.ExpectInLaterStarts({{m_Package.Own, "Rock.txt", "3"}, {m_Package.Rock, "Rock.txt", "3"}});
}

TEST_F(FirstManifest, AFileThatWasRenamedBeforeItHasThePublishedGuid)
{
    const GUID saved = RenameAndSave("Rock.txt", "Stone.txt");
    EXPECT_NE(saved, m_Package.Rock);
    StartWithoutTheCache();
    TakeTheManifest();
    ExpectTheRockAt("Stone.txt", {m_Package.Rock, saved});
}

// A start does not read a file that did not change, so the row of the renamed file still has the GUID from before.
TEST_F(FirstManifest, AFileThatWasRenamedJustBeforeItHasThePublishedGuid)
{
    const GUID saved = RenameAndSave("Rock.txt", "Stone.txt");
    EXPECT_NE(saved, m_Package.Rock);
    TakeTheManifest();
    ExpectTheRockAt("Stone.txt", {m_Package.Rock, saved});
}

TEST_F(FirstManifest, AFileThatWasRenamedWhileTheEditorWasClosedHasThePublishedGuid)
{
    fs::rename(m_Package.File("Rock.txt"), m_Package.File("Stone.txt"));
    m_Package.Start([](AssetRegistry&) {});
    TakeTheManifest();
    ExpectTheRockAt("Stone.txt",
                    {m_Package.Rock, AssetRegistry::DeriveGuidForSourcePath("town", "Stone.txt")});
}

TEST_F(FirstManifest, AFileThatWasRenamedTwiceHasThePublishedGuid)
{
    const GUID saved = RenameAndSave("Rock.txt", "Stone.txt");
    StartWithoutTheCache();
    const GUID savedLater = RenameAndSave("Stone.txt", "Oak.txt");
    EXPECT_NE(savedLater, saved);
    TakeTheManifest();
    ExpectTheRockAt("Oak.txt", {m_Package.Rock, saved, savedLater});
}

TEST_F(FirstManifest, AFileThatWasRenamedBeforeItIsFoundAfterTheNextRename)
{
    (void)RenameAndSave("Rock.txt", "Stone.txt");
    StartWithoutTheCache();
    TakeTheManifest();
    m_Package.Start([](AssetRegistry&) {});
    fs::rename(m_Package.File("Stone.txt"), m_Package.File("Oak.txt"));
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Oak.txt", "2"}});
}

// The rock gets the name that another file had before. That file keeps the GUID that scenes have for it.
TEST_F(FirstManifest, AFileWhoseEarlierNameTheRockHasKeepsItsReferences)
{
    (void)RenameAndSave("Rock.txt", "Stone.txt");
    StartWithoutTheCache();
    GUID moss;
    m_Package.Start([&](AssetRegistry& registry) {
        m_Package.Rename(registry, "Own.txt", "Moss.txt");
        moss = registry.ResolveGuid(m_Package.Own);
        m_Package.Rename(registry, "Stone.txt", "Own.txt");
    });
    EXPECT_NE(moss, m_Package.Own);
    TakeTheManifest();
    m_Package.ExpectInLaterStarts(
        {{m_Package.Rock, "Own.txt", "2"}, {m_Package.Own, "Moss.txt", ""}, {moss, "Moss.txt", ""}});
}

// The manifest brings the rock under its old name again: each of the two files has its own GUID.
TEST_F(FirstManifest, AFileThatComesBackWithItHasThePublishedGuid)
{
    const GUID saved = RenameAndSave("Rock.txt", "Stone.txt");
    StartWithoutTheCache();
    TakeTheManifest();
    m_Package.Bring("Rock.txt", "a rock");
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Rock.txt", ""}, {saved, "Stone.txt", "2"}});
    m_Package.Start([&](AssetRegistry& registry) {
        const GUID part = GUID::Derive(m_Package.Rock, kPart);
        EXPECT_EQ(registry.ResolveGuid(part), part);
    });
}

// The manifest names the file under the name that a person gave to the rock, so that file keeps its GUID.
TEST_F(FirstManifest, AFileThatHasTheNameOfAnotherPublishedOneIsStillFound)
{
    m_Package.Start([&](AssetRegistry& registry) {
        m_Package.Delete(registry, "Tree.txt");
        m_Package.Rename(registry, "Rock.txt", "Tree.txt");
    });
    StartWithoutTheCache();
    TakeTheManifest();
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Tree.txt", ""}, {m_Package.Tree, "Tree.txt", ""}});
}

// The same, with the row that the rock has from before the rename: the file has the row of the tree, without settings.
TEST_F(FirstManifest, AFileThatHasTheNameOfAnotherPublishedOneSinceTheLastSessionIsStillFound)
{
    m_Package.Start([&](AssetRegistry& registry) {
        m_Package.Delete(registry, "Tree.txt");
        m_Package.Rename(registry, "Rock.txt", "Tree.txt");
    });
    TakeTheManifest();
    m_Package.ExpectInLaterStarts({{m_Package.Rock, "Tree.txt", ""}, {m_Package.Tree, "Tree.txt", ""}});
}

// Neither name has a file. What a save writes must be good on the computers that have the file.
TEST_F(FirstManifest, AFileThatIsGoneKeepsThePublishedGuid)
{
    (void)RenameAndSave("Rock.txt", "Stone.txt");
    StartWithoutTheCache();
    fs::remove(m_Package.File("Stone.txt"));
    TakeTheManifest();
    const GUID part = GUID::Derive(m_Package.Rock, kPart);
    m_Package.Start([&](AssetRegistry& registry) {
        EXPECT_EQ(registry.ResolveGuid(m_Package.Rock), m_Package.Rock);
        EXPECT_EQ(registry.ResolveGuid(part), part);
    });
    m_Package.Bring("Rock.txt", "a rock");
    m_Package.Start([&](AssetRegistry& registry) {
        EXPECT_EQ(m_Package.FileOf(registry, m_Package.Rock), "Rock.txt");
        EXPECT_EQ(registry.ResolveGuid(m_Package.Rock), m_Package.Rock);
        EXPECT_EQ(registry.ResolveGuid(part), part);
    });
}

INSTANTIATE_TEST_SUITE_P(Packages, PublishedPackageUpdate,
                         ::testing::Values(PackageKind::Published, PackageKind::PublishedFromElsewhere), NameOf);
