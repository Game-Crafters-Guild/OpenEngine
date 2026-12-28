#include "VCSIntegration/VCSPathKey.h"
#include <gtest/gtest.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

#include <cstdlib>
#include <cwctype>
#include <fstream>
#include <random>
#include <string>
#include <system_error>
#include <vector>

using GameEngine::PathToUtf8;
using GameEngine::VCS::PathArgument;
using GameEngine::VCS::PathArgumentForm;
using GameEngine::VCS::RefusedPathWarning;
using GameEngine::VCS::RepoRelative;
using GameEngine::VCS::RepositoryPath;
using GameEngine::VCS::RepositoryPathRefusal;
using GameEngine::VCS::ResolveRepositoryPath;
namespace fs = std::filesystem;

namespace
{

// A folder of its own under the system's temporary folder, removed with all that it holds.
class ScratchFolder
{
public:
    ScratchFolder()
    {
        std::random_device device;
        m_Path = fs::temp_directory_path() / ("ge-vcs-resolve-" + std::to_string(device()));
        fs::create_directories(m_Path);
    }

    ~ScratchFolder()
    {
        std::error_code error;
        // Remove each link first, so that the removal does not go through it.
        for (const fs::path& link : m_Links)
            fs::remove(link, error);
        fs::remove_all(m_Path, error);
    }

    ScratchFolder(const ScratchFolder&) = delete;
    ScratchFolder& operator=(const ScratchFolder&) = delete;

    const fs::path& Path() const { return m_Path; }

    // A folder link at `link` to the folder `target`: a junction on Windows, a symbolic link elsewhere.
    bool Link(const fs::path& link, const fs::path& target)
    {
        m_Links.push_back(link);
#if defined(_WIN32)
        const std::wstring command = L"cmd.exe /C mklink /J \"" + link.wstring() + L"\" \"" + target.wstring() + L"\" >NUL";
        return _wsystem(command.c_str()) == 0;
#else
        std::error_code error;
        fs::create_directory_symlink(target, link, error);
        return !error;
#endif
    }

private:
    fs::path m_Path;
    std::vector<fs::path> m_Links;
};

struct ResolveRow
{
    std::string Name;
    fs::path File;
    fs::path Root;
    RepositoryPathRefusal Refusal;
    // The generic form of RepositoryPath::Relative when Refusal is None.
    std::string Relative;
};

void WriteText(const fs::path& path)
{
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << "text\n";
}

} // namespace

TEST(VCSPathKey, EmptyInputs)
{
    EXPECT_TRUE(RepoRelative({}, {}).empty());
    EXPECT_TRUE(RepoRelative("/repo/a", {}).empty());
    EXPECT_TRUE(RepoRelative({}, "/repo").empty());
}

TEST(VCSPathKey, NonexistentChildNeedsNoFilesystemResolution)
{
    EXPECT_EQ(RepoRelative("/nonexistent-vcs-test/Assets/Mesh.fbx", "/nonexistent-vcs-test").generic_string(),
              "Assets/Mesh.fbx");
}

TEST(VCSPathKey, PreservesFilenameCaseAndSpaces)
{
    EXPECT_EQ(RepoRelative("/repo/Assets/My Model.FBX", "/repo").generic_string(), "Assets/My Model.FBX");
}

TEST(VCSPathKey, NormalizesDotSegments)
{
    EXPECT_EQ(RepoRelative("/repo/Assets/../Materials/./a.material", "/repo").generic_string(),
              "Materials/a.material");
}

TEST(VCSPathKey, RootItselfIsDot)
{
    EXPECT_EQ(RepoRelative("/repo", "/repo").generic_string(), ".");
}

TEST(VCSPathKey, TrailingRootSeparator)
{
    EXPECT_EQ(RepoRelative("/repo/Assets/a.png", "/repo/").generic_string(), "Assets/a.png");
}

TEST(VCSPathKey, OutsideRootMatchesPreviousFallback)
{
    const fs::path root = fs::temp_directory_path() / "vcs-path-key-nonexistent-repo";
    const fs::path file = fs::temp_directory_path() / "vcs-path-key-other" / "a.txt";
    std::error_code ec;
    const auto expected = fs::relative(file, root, ec);
    EXPECT_EQ(RepoRelative(file, root), ec ? fs::path{} : expected);
}

TEST(VCSPathKey, RelativeInputs)
{
    EXPECT_EQ(RepoRelative("repo/Assets/a.png", "repo").generic_string(), "Assets/a.png");
}

TEST(VCSRepositoryPath, EachKindOfPathGetsItsRepositoryFormOrItsReason)
{
    ScratchFolder scratch;
    const fs::path root = scratch.Path() / "Repo";
    const fs::path sibling = scratch.Path() / "Sibling";
    WriteText(root / "Main.scene");
    WriteText(root / "..cache");
    WriteText(sibling / "x.png");
    fs::create_directories(root / "Assets");

    std::vector<ResolveRow> rows = {
        {"a file inside", root / "Main.scene", root, RepositoryPathRefusal::None, "Main.scene"},
        {"a missing file inside", root / "Assets" / "missing.png", root, RepositoryPathRefusal::None,
         "Assets/missing.png"},
        {"a file whose name begins with two dots", root / "..cache", root, RepositoryPathRefusal::None, "..cache"},
        {"a path through a missing folder and '..' back in", root / "nope" / ".." / ".." / "Repo" / "Main.scene", root,
         RepositoryPathRefusal::None, "Main.scene"},
        {"the root", root, root, RepositoryPathRefusal::Root, ""},
        {"the root with a separator at its end", root / "", root, RepositoryPathRefusal::Root, ""},
        {"a file in a sibling folder", sibling / "x.png", root, RepositoryPathRefusal::Outside, ""},
        {"a relative name that names nothing in the current folder", "ge-vcs-no-such-file.png", root,
         RepositoryPathRefusal::Outside, ""},
        {"an empty path", fs::path(), root, RepositoryPathRefusal::Unresolved, ""},
    };

    // A link inside the repository that points out of it, and a link outside it that points in.
    ASSERT_TRUE(scratch.Link(root / "Out", sibling));
    ASSERT_TRUE(scratch.Link(scratch.Path() / "In", root));
    rows.push_back({"a file through a link inside that points out", root / "Out" / "x.png", root,
                    RepositoryPathRefusal::Outside, ""});
    rows.push_back({"a file through a link outside that points in", scratch.Path() / "In" / "Main.scene", root,
                    RepositoryPathRefusal::None, "Main.scene"});
    rows.push_back({"a real file with the root opened through a link", root / "Main.scene", scratch.Path() / "In",
                    RepositoryPathRefusal::None, "Main.scene"});
    rows.push_back({"a file and the root both through a link", scratch.Path() / "In" / "Main.scene",
                    scratch.Path() / "In", RepositoryPathRefusal::None, "Main.scene"});

#if defined(_WIN32)
    std::wstring upper = (root / "Main.scene").wstring();
    ::CharUpperW(upper.data());
    rows.push_back({"a file in upper case", upper, root, RepositoryPathRefusal::None, "Main.scene"});
    std::wstring upperMissing = (root / "Assets" / "missing.png").wstring();
    ::CharUpperW(upperMissing.data());
    rows.push_back({"a missing file in upper case", upperMissing, root, RepositoryPathRefusal::None,
                    "Assets/MISSING.PNG"});
    std::wstring lowerDrive = (root / "Main.scene").wstring();
    lowerDrive[0] = static_cast<wchar_t>(std::towlower(lowerDrive[0]));
    rows.push_back({"a lower-case drive letter", lowerDrive, root, RepositoryPathRefusal::None, "Main.scene"});
    rows.push_back({"a long-path prefix", L"\\\\?\\" + (root / "Main.scene").wstring(), root,
                    RepositoryPathRefusal::None, "Main.scene"});
    // A drive letter that names no volume here: its root differs from the repository's, as for another drive.
    const DWORD drives = ::GetLogicalDrives();
    for (wchar_t letter = L'Z'; letter >= L'D'; --letter)
    {
        if ((drives & (1u << (letter - L'A'))) == 0)
        {
            rows.push_back({"a path on another drive", std::wstring(1, letter) + L":\\Repo\\Main.scene", root,
                            RepositoryPathRefusal::Outside, ""});
            break;
        }
    }
    // 8.3 names exist only where the volume makes them.
    std::wstring shortRoot(MAX_PATH, L'\0');
    const DWORD shortLength = ::GetShortPathNameW(root.c_str(), shortRoot.data(), MAX_PATH);
    shortRoot.resize(shortLength < MAX_PATH ? shortLength : 0);
    if (!shortRoot.empty() && fs::path(shortRoot) != root)
    {
        rows.push_back({"a file with the root in 8.3 form", fs::path(shortRoot) / "Main.scene", root,
                        RepositoryPathRefusal::None, "Main.scene"});
        rows.push_back({"a long file with the root opened in 8.3 form", root / "Main.scene", fs::path(shortRoot),
                        RepositoryPathRefusal::None, "Main.scene"});
    }
#endif

    for (const ResolveRow& row : rows)
    {
        const RepositoryPath resolved = ResolveRepositoryPath(row.File, row.Root);
        EXPECT_EQ(resolved.Refusal, row.Refusal) << row.Name;
        EXPECT_EQ(PathToUtf8(resolved.Relative), row.Relative) << row.Name;
        EXPECT_FALSE(resolved.Error) << row.Name << ": " << resolved.Error.message();
    }
}

TEST(VCSRepositoryPath, APathThatTheSystemCannotResolveGivesTheSystemsReason)
{
#if defined(_WIN32)
    // A device name: the system opens it, but cannot give its final path.
    const fs::path invalid = "CON";
#else
    // Linux and macOS refuse a name longer than 255 bytes.
    const fs::path invalid = fs::temp_directory_path() / std::string(300, 'a') / "x.png";
#endif
    const RepositoryPath resolved = ResolveRepositoryPath(invalid, fs::temp_directory_path());
    EXPECT_EQ(resolved.Refusal, RepositoryPathRefusal::Unresolved);
    EXPECT_TRUE(resolved.Error);
    EXPECT_TRUE(resolved.Relative.empty());
}

TEST(VCSRepositoryPath, TheWarningTellsEachReasonApartAndStatesTheFix)
{
    const fs::path root = "C:/Projects/Game";
    RepositoryPath refused;

    refused.Refusal = RepositoryPathRefusal::Outside;
    EXPECT_EQ(RefusedPathWarning("Git", "revert", "C:/Other/x.png", root, refused),
              "Git: cannot revert 'C:/Other/x.png': the path is outside the repository 'C:/Projects/Game'. Choose a "
              "file inside the repository.");

    refused.Refusal = RepositoryPathRefusal::Root;
    EXPECT_EQ(RefusedPathWarning("SVN", "add", root, root, refused),
              "SVN: cannot add 'C:/Projects/Game': the path is the root of the repository, and the tool reads the root "
              "as every file. Choose a file inside the repository.");

    refused.Refusal = RepositoryPathRefusal::Unresolved;
    EXPECT_EQ(RefusedPathWarning("Lore", "revert", fs::path(), root, refused),
              "Lore: cannot revert: the path is empty. Choose a file inside the repository 'C:/Projects/Game'.");

    refused.Error = std::make_error_code(std::errc::permission_denied);
    const std::string unresolved = RefusedPathWarning("Diversion", "revert", "C:/Projects/Game/x.png", root, refused);
    EXPECT_EQ(unresolved, "Diversion: cannot revert 'C:/Projects/Game/x.png': the system cannot resolve the path (" +
                              refused.Error.message() +
                              "). Make sure that the path is correct and that its folders can be read, then try "
                              "again.");
}

TEST(VCSPathArgument, APathThatBeginsWithADashGetsADotSlashForAToolWithNoEndOfOptions)
{
    EXPECT_EQ(PathArgument("-x.scene", PathArgumentForm::NoEndOfOptions), "./-x.scene");
    EXPECT_EQ(PathArgument("-Assets\\x.scene", PathArgumentForm::NoEndOfOptions), "./-Assets\\x.scene");
    EXPECT_EQ(PathArgument("Assets/-x.scene", PathArgumentForm::NoEndOfOptions), "Assets/-x.scene");
    EXPECT_EQ(PathArgument("Assets\\x.scene", PathArgumentForm::NoEndOfOptions), "Assets\\x.scene");
    EXPECT_EQ(PathArgument("\xD7\x90\xE6\x97\xA5.scene", PathArgumentForm::NoEndOfOptions), "\xD7\x90\xE6\x97\xA5.scene");
}

TEST(VCSPathArgument, AGitPathspecReadsEachLetterOfThePathAsItself)
{
    // Windows refuses '*', '?' and ':' in a file name, so only the argument's form shows them.
    EXPECT_EQ(PathArgument("a[1].png", PathArgumentForm::GitPathspec), ":(literal)a[1].png");
    EXPECT_EQ(PathArgument("Assets\\a*.png", PathArgumentForm::GitPathspec), ":(literal)Assets\\a*.png");
    EXPECT_EQ(PathArgument("a?.png", PathArgumentForm::GitPathspec), ":(literal)a?.png");
    EXPECT_EQ(PathArgument(":(top)a.png", PathArgumentForm::GitPathspec), ":(literal):(top)a.png");
    EXPECT_EQ(PathArgument("Assets/A[1].png", PathArgumentForm::GitPathspecIgnoringCase),
              ":(icase,literal)Assets/A[1].png");
    EXPECT_EQ(PathArgument("a[1].png", PathArgumentForm::GitPath), "a[1].png");
}

TEST(VCSPathArgument, ASubversionPathThatHoldsAnAtSignEndsInAnAtSign)
{
    // svn reads the text after the last '@' as a peg revision, and an empty one as no revision.
    EXPECT_EQ(PathArgument("Assets\\icon@2x.png", PathArgumentForm::Subversion), "Assets\\icon@2x.png@");
    EXPECT_EQ(PathArgument("a@b@c.png", PathArgumentForm::Subversion), "a@b@c.png@");
    EXPECT_EQ(PathArgument("Assets\\icon.png", PathArgumentForm::Subversion), "Assets\\icon.png");
}

TEST(VCSPathArgument, AGitOrSubversionPathStaysAsItIsAfterTheEndOfOptions)
{
    EXPECT_EQ(PathArgument("-x.scene", PathArgumentForm::GitPath), "-x.scene");
    EXPECT_EQ(PathArgument("Assets\\x.scene", PathArgumentForm::GitPath), "Assets\\x.scene");
    EXPECT_EQ(PathArgument("-x.scene", PathArgumentForm::Subversion), "-x.scene");
    EXPECT_EQ(PathArgument("Assets\\x.scene", PathArgumentForm::Subversion), "Assets\\x.scene");
}
