#include "Types/PathUtils.h"

#include "Memory/AllocationCountScope.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
namespace fs = std::filesystem;

TEST(PathUtilsTests, AFileInsideTheRootIsSpelledRelativeToIt)
{
    EXPECT_EQ(RelativePathUnderRoot("/proj/Shaders/Surfaces/mine.glsl", "/proj/Shaders"),
              fs::path("Surfaces/mine.glsl"));
}

TEST(PathUtilsTests, BothSidesAreNormalisedBeforeComparing)
{
    EXPECT_EQ(RelativePathUnderRoot("/proj/Shaders/../Shaders/./a.glsl", "/proj/Shaders/"),
              fs::path("a.glsl"));
}

TEST(PathUtilsTests, OutsideTheRootIsEmpty)
{
    EXPECT_TRUE(RelativePathUnderRoot("/elsewhere/a.glsl", "/proj/Shaders").empty());
    EXPECT_TRUE(RelativePathUnderRoot("/proj/a.glsl", "/proj/Shaders").empty())
        << "a sibling of the root walks out through ..";
    EXPECT_TRUE(RelativePathUnderRoot("Surfaces/a.glsl", "/proj/Shaders").empty())
        << "a relative path shares no root with an absolute one";
}

TEST(PathUtilsTests, TheRootItselfIsNotUnderTheRoot)
{
    EXPECT_TRUE(RelativePathUnderRoot("/proj/Shaders", "/proj/Shaders").empty());
    EXPECT_TRUE(RelativePathUnderRoot("/proj/Shaders/", "/proj/Shaders").empty());
}

TEST(PathUtilsTests, APathEndsWithWholeSegmentsOnly)
{
    EXPECT_TRUE(EndsWithPathSegments("Native/Include/Sim/Queue.h", "Sim/Queue.h"));
    EXPECT_TRUE(EndsWithPathSegments("Sim/Queue.h", "Sim/Queue.h")) << "the whole path is its own suffix";
    EXPECT_FALSE(EndsWithPathSegments("Native/SimQueue.h", "Queue.h")) << "a suffix inside a name is no segment";
    EXPECT_FALSE(EndsWithPathSegments("Queue.h", "Sim/Queue.h")) << "a suffix longer than the path";
}

TEST(PathUtilsTests, AnEmptyRootContainsNothing)
{
    EXPECT_TRUE(RelativePathUnderRoot("/proj/Shaders/a.glsl", "").empty());
}

TEST(PathUtilsTests, ANameThatStartsWithTwoDotsIsNotAWalkOut)
{
    EXPECT_EQ(RelativePathUnderRoot("/proj/Shaders/..hidden.glsl", "/proj/Shaders"),
              fs::path("..hidden.glsl"));
}

TEST(PathUtilsTests, AUtf8StringBecomesThePathOfTheSameCharacters)
{
    const std::string utf8 = "Gr\xC3\xB6\xC3\x9F" "e/caf\xC3\xA9.txt"; // "Größe/café.txt" in UTF-8
    const fs::path path = PathFromUtf8(utf8);
    EXPECT_EQ(path.filename(), fs::path(u8"caf\u00E9.txt"));
    EXPECT_EQ(path.parent_path(), fs::path(u8"Gr\u00F6\u00DFe"));
}

// The name has one component: for a name with a separator, libstdc++ also allocates the path's
// list of components.
TEST(PathUtilsTests, APathFromALongUtf8NameAsksForItsStorageOnce)
{
    const std::string name = std::string(196, 'a') + ".png";
    std::uint64_t requests = 0;
    {
        Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
        const fs::path path = PathFromUtf8(name);
        requests = allocations.Count();
    }
    EXPECT_EQ(requests, 1u) << "a path from a 200-byte name asks for its storage once";
}

TEST(PathUtilsTests, APathFromUtf8HoldsTheNativeStringOfThePathOfTheSameUtf8Units)
{
    const std::string_view backing = "Assets/a.pngTrailing";
    const std::string_view inputs[] = {
        "Assets/Textures/rock_albedo.png",
        "Gr\xC3\xB6\xC3\x9F" "e/caf\xC3\xA9.txt",         // characters of two bytes
        "\xE6\x97\xA5\xE6\x9C\xAC/\xF0\x9F\x8C\xB2.mesh", // characters of three and four bytes
        "",
        "/Root//Doubled/Trailing/",
        "Folder\\Name.txt", // a separator on Windows only
        backing.substr(0, 12), // "Assets/a.png", with no terminator after it
    };
    for (const std::string_view utf8 : inputs)
    {
        const fs::path fromUnits(std::u8string_view(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
        EXPECT_EQ(PathFromUtf8(utf8).native(), fromUnits.native()) << utf8;
    }
}

// Text that is not valid UTF-8 gives nothing on every platform: PathFromUtf8 throws for it on Windows and
// keeps its bytes elsewhere.
TEST(PathUtilsTests, PathFromUtf8IfValidGivesThePathOfValidTextAndNothingForOtherBytes)
{
    const std::string_view utf8Inputs[] = {"Gr\xC3\xB6\xC3\x9F" "e/caf\xC3\xA9.txt", ""};
    for (const std::string_view utf8 : utf8Inputs)
    {
        const std::optional<fs::path> path = PathFromUtf8IfValid(utf8);
        ASSERT_TRUE(path.has_value()) << utf8;
        EXPECT_EQ(path->native(), PathFromUtf8(utf8).native()) << utf8;
    }
    const std::string_view notUtf8[] = {
        "Parts/caf\x82.scene",      // code page 437 text
        "Parts/\xED\xA0\x80.scene", // a UTF-16 surrogate half
        "Parts/\xC0\xAF.scene",     // a character not in its shortest form
        "Parts/\xE6\x97",           // a character cut short at the end
    };
    for (const std::string_view utf8 : notUtf8)
    {
        std::optional<fs::path> path;
        EXPECT_NO_THROW(path = PathFromUtf8IfValid(utf8));
        EXPECT_FALSE(path.has_value()) << utf8;
    }
}

// The active code page on Windows (1252 on a Western system) has no character for 日本, so a
// conversion through it throws.
TEST(PathUtilsTests, APathBecomesUtf8WithForwardSlashesForAnyCharacters)
{
    const fs::path path = fs::path(u8"\u65E5\u672C") / u8"caf\u00E9.txt";
    EXPECT_EQ(PathToUtf8(path), "\xE6\x97\xA5\xE6\x9C\xAC/caf\xC3\xA9.txt"); // "日本/café.txt" in UTF-8
}

TEST(PathUtilsTests, ACharacterOutsideTheBasicPlaneKeepsItsFourBytes)
{
    const fs::path path = fs::path(u8"Icons") / u8"\U0001F600.png";
    EXPECT_EQ(PathToUtf8(path), "Icons/\xF0\x9F\x98\x80.png"); // "Icons/😀.png" in UTF-8
}

// The native form keeps the separators of the path: a backslash on Windows, where PathToUtf8 gives '/'. On Windows
// a half of a surrogate pair with no other half becomes U+FFFD; on macOS and Linux each byte stays, UTF-8 or not.
TEST(PathUtilsTests, APathBecomesUtf8InItsNativeForm)
{
#ifdef _WIN32
    constexpr wchar_t kHighSurrogate = 0xD83D;
    std::wstring unpaired = L"Out";
    unpaired += kHighSurrogate; // a high half with no low half after it
    std::string utf8;
    EXPECT_NO_THROW(utf8 = PathToNativeUtf8(fs::path(u8"日本") / unpaired));
    EXPECT_EQ(utf8, "\xE6\x97\xA5\xE6\x9C\xAC\\Out\xEF\xBF\xBD"); // "日本\Out" then U+FFFD in UTF-8
    EXPECT_EQ(PathToNativeUtf8(fs::path(u8"日本") / u8"café.txt"),
              "\xE6\x97\xA5\xE6\x9C\xAC\\caf\xC3\xA9.txt"); // "日本\café.txt" in UTF-8
#else
    const fs::path path = fs::path(u8"日本") / "caf\xE9.txt"; // é in Latin-1: a byte that is not UTF-8
    EXPECT_EQ(PathToNativeUtf8(path), "\xE6\x97\xA5\xE6\x9C\xAC/caf\xE9.txt");
#endif
}

namespace
{

template <class View>
concept CanScanForUnpairedSurrogates = requires(View view) { FindUnpairedSurrogate(view); };

// The scan takes char16_t units, and wchar_t units, which hold UTF-16 on Windows. It refuses char and char32_t units at
// compile time.
static_assert(CanScanForUnpairedSurrogates<std::u16string_view> && CanScanForUnpairedSurrogates<std::wstring_view>);
static_assert(!CanScanForUnpairedSurrogates<std::string_view> && !CanScanForUnpairedSurrogates<std::u32string_view>);

} // namespace

// The scan of UTF-16 text works on every platform: a whole pair passes, and each half without its other half is found.
TEST(PathUtilsTests, TheSurrogateScanFindsEachHalfOfAPairWithoutItsOtherHalf)
{
    constexpr char16_t kHighSurrogate = 0xD83D;
    constexpr char16_t kLowSurrogate = 0xDE00;
    const std::u16string pair = {u'a', kHighSurrogate, kLowSurrogate, u'b'};
    EXPECT_EQ(FindUnpairedSurrogate(std::u16string_view(pair)), pair.size());
    EXPECT_EQ(FindUnpairedSurrogate(std::u16string_view(u"plain")), 5u);

    // A low half first, then a high half at the end: the scan finds both, one after the other.
    const std::u16string halves = {u'a', kLowSurrogate, kHighSurrogate, kLowSurrogate, kHighSurrogate};
    EXPECT_EQ(FindUnpairedSurrogate(std::u16string_view(halves)), 1u);
    EXPECT_EQ(FindUnpairedSurrogate(std::u16string_view(halves), 2), 4u);
    EXPECT_EQ(FindUnpairedSurrogate(std::u16string_view(halves), 5), halves.size());

    const std::u16string highThenText = {kHighSurrogate, u'x'};
    EXPECT_EQ(FindUnpairedSurrogate(std::u16string_view(highThenText)), 0u);
}

#ifdef _WIN32
// The native form on Windows is UTF-16, and the file system takes a name that is not valid UTF-16.
TEST(PathUtilsTests, EachUnitOfANameThatIsNotValidUtf16BecomesTheReplacementCharacter)
{
    constexpr wchar_t kHighSurrogate = 0xD83D;
    constexpr wchar_t kLowSurrogate = 0xDE00;
    std::wstring name = L"a";
    name += kHighSurrogate; // a high half with no low half after it
    name += L"b";
    name += kLowSurrogate; // a low half with no high half before it
    name += kLowSurrogate;
    const fs::path path = fs::path(L"Folder") / name;

    std::string utf8;
    EXPECT_NO_THROW(utf8 = PathToUtf8(path));
    EXPECT_EQ(utf8, "Folder/a\xEF\xBF\xBD" "b\xEF\xBF\xBD\xEF\xBF\xBD"); // U+FFFD is EF BF BD in UTF-8
}

// A replaced unit next to a valid pair: the pair keeps its four bytes on both sides of the unit.
TEST(PathUtilsTests, AValidPairNextToAnUnpairedUnitKeepsItsFourBytes)
{
    constexpr wchar_t kHighSurrogate = 0xD83D;
    constexpr wchar_t kLowSurrogate = 0xDE00;
    std::wstring pairThenUnit;
    pairThenUnit += kHighSurrogate;
    pairThenUnit += kLowSurrogate;
    pairThenUnit += kLowSurrogate;
    std::wstring unitThenPair;
    unitThenPair += kLowSurrogate;
    unitThenPair += kHighSurrogate;
    unitThenPair += kLowSurrogate;

    EXPECT_EQ(PathToUtf8(fs::path(pairThenUnit)), "\xF0\x9F\x98\x80\xEF\xBF\xBD"); // U+1F600 then U+FFFD
    EXPECT_EQ(PathToUtf8(fs::path(unitThenPair)), "\xEF\xBF\xBD\xF0\x9F\x98\x80"); // U+FFFD then U+1F600
}

TEST(PathUtilsTests, ANameThatIsNotValidUtf16HasNoExactUtf8Form)
{
    constexpr wchar_t kHighSurrogate = 0xD83D;
    std::wstring name = L"Out";
    name += kHighSurrogate;
    EXPECT_FALSE(HasExactUtf8Form(fs::path(name)));
    EXPECT_FALSE(HasExactUtf8Form(fs::path(name) / "Build")) << "a folder above the name counts too";
}

// The program name is not an argument, a separator does not change, and an unpaired unit becomes U+FFFD.
TEST(PathUtilsTests, TheArgumentsOfAWideMainBecomeUtf8AndAnUnpairedUnitDoesNotThrow)
{
    constexpr wchar_t kHighSurrogate = 0xD83D;
    std::wstring unpaired = L"Out";
    unpaired += kHighSurrogate;
    std::wstring program = L"Tool.exe";
    std::wstring path = L"C:\\\u65E5\u672C\\a.txt";
    std::wstring flag = L"--project";
    wchar_t* argv[] = {program.data(), flag.data(), path.data(), unpaired.data()};

    std::vector<std::string> arguments;
    EXPECT_NO_THROW(arguments = Utf8Arguments(4, argv));
    EXPECT_EQ(arguments, (std::vector<std::string>{"--project", "C:\\\xE6\x97\xA5\xE6\x9C\xAC\\a.txt",
                                                   "Out\xEF\xBF\xBD"}));
}
#endif

TEST(PathUtilsTests, AValidNameHasAnExactUtf8Form)
{
    EXPECT_TRUE(HasExactUtf8Form(fs::path(u8"Größe") / u8"\U0001F600.png"));
    EXPECT_TRUE(HasExactUtf8Form(fs::path()));
}

TEST(PathUtilsTests, TheLowerCaseExtensionKeepsItsDot)
{
    EXPECT_EQ(LowerCaseExtension("Textures/Photo.PNG"), ".png");
    EXPECT_EQ(LowerCaseExtension("Scene.Scene"), ".scene");
    EXPECT_EQ(LowerCaseExtension("archive.TAR.GZ"), ".gz") << "only the last extension counts";
}

TEST(PathUtilsTests, ANameWithNoExtensionHasAnEmptyLowerCaseExtension)
{
    EXPECT_EQ(LowerCaseExtension("Folder/Makefile"), "");
    EXPECT_EQ(LowerCaseExtension("Folder/.gitignore"), "") << "a leading dot starts a name, not an extension";
    EXPECT_EQ(LowerCaseExtension(""), "");
}

TEST(PathUtilsTests, TheLowerCaseFileNameIsUtf8WithOnlyItsAsciiLettersFolded)
{
    EXPECT_EQ(LowerCaseFileName("Shaders/Tint.GLSL"), "tint.glsl");
    // Greek capital omega and Hebrew alef: no code page holds both.
    EXPECT_EQ(LowerCaseFileName(PathFromUtf8("Shaders/\xCE\xA9\xD7\x90_Tint.GLSL")), "\xCE\xA9\xD7\x90_tint.glsl");
    EXPECT_EQ(LowerCaseFileName("Shaders/"), "") << "a path that ends in a separator has no file name";
}

TEST(PathUtilsTests, ARelativePathInsideTheRootIsContained)
{
    EXPECT_TRUE(IsContainedRelativePath("a.bin"));
    EXPECT_TRUE(IsContainedRelativePath(".Cache/Shaders/a/program.shaderpkg"));
    EXPECT_TRUE(IsContainedRelativePath("Assets/console.txt")) << "a device name is only a whole name";
    EXPECT_TRUE(IsContainedRelativePath("Assets/com10.txt"));
    EXPECT_TRUE(IsContainedRelativePath("Assets/lpt.txt"));
    EXPECT_TRUE(IsContainedRelativePath("Assets/nul_texture.png"));
}

TEST(PathUtilsTests, APathThatLeavesTheRootOrNamesADriveIsNotContained)
{
    const std::string_view paths[] = {"",   "/a.bin", "../a.bin", "a/../../b", "a//b", "a/./b",
                                      "a/", "a\\b",   "C:a.bin",  std::string_view("a\0b", 3)};
    for (const std::string_view path : paths)
        EXPECT_FALSE(IsContainedRelativePath(path)) << path;
}

// An archive made on one platform is read on every other, so the names Windows opens as a device or renames are
// refused everywhere.
TEST(PathUtilsTests, AWindowsDeviceNameOrAPartThatEndsInADotOrASpaceIsNotContained)
{
    for (const std::string_view path :
         {"CON", "a/con", "a/Con.txt", "a/NUL.tar.gz", "prn", "AUX.json", "nul .txt", "COM0", "com9.log", "LPT1",
          "Lpt0.bin", "COM\xC2\xB9", "lpt\xC2\xB3.txt", "a/file.", "a/file ", "folder./a.bin", "folder /a.bin",
          "conin$", "a/CONOUT$.log"})
        EXPECT_FALSE(IsContainedRelativePath(path)) << path;
}

// Only the name before the first dot counts as a device name, and only a whole one.
TEST(PathUtilsTests, AWindowsSpecialPathPartIsADeviceNameBeforeTheFirstDotOrEndsInADotOrASpace)
{
    for (const std::string_view part : {"CON", "con.txt", "Aux.tar.gz", "nul .txt", "COM0", "lpt9", "COM\xC2\xB9",
                                        "CONOUT$", "file.", "file "})
        EXPECT_TRUE(IsWindowsSpecialPathPart(part)) << part;
    for (const std::string_view part : {"", "Console", "COM10", "con_", "con_.txt", ".con", "a.con", "LPT", "file"})
        EXPECT_FALSE(IsWindowsSpecialPathPart(part)) << part;
}

// Windows creates no file whose name holds < > " | ? * or a control character, so an archive refuses each of them
// when it is packed, on every platform.
TEST(PathUtilsTests, ANameWithACharacterThatWindowsRefusesIsNotContained)
{
    for (const std::string_view path : {"a<b.txt", "a/b>.txt", "Assets/\"quoted\".png", "a|b", "what?.txt",
                                        "Assets/*.mesh", "folder?/a.bin"})
        EXPECT_FALSE(IsContainedRelativePath(path)) << path;
    for (char control = 1; control < 32; ++control)
    {
        const std::string path = std::string("Assets/a") + control + "b.txt";
        EXPECT_FALSE(IsContainedRelativePath(path)) << "control character " << static_cast<int>(control);
    }
    EXPECT_TRUE(IsContainedRelativePath("Assets/a b (1) [x] {y} #z %20 & = + ~ ! @ $ ^ ' ; , .txt"))
        << "every other printable ASCII character stays allowed";
}

// FoldPathCase lowers the ASCII letters of a path where letter case is ignored and keeps them where it is kept, on
// every platform, and a name that the code page cannot hold passes through it.
TEST(PathUtilsTests, FoldPathCaseLowersAsciiLettersOnlyWhereLetterCaseIsIgnored)
{
    // Compared as UTF-8 text: gtest prints a failed path through the code page, which throws here.
    const fs::path upper = fs::path(u8"C:/Proj/Assets/\u65E5\u672C/Enemy.CPP");
    const fs::path lower = fs::path(u8"c:/proj/assets/\u65E5\u672C/enemy.cpp");
    EXPECT_EQ(PathToUtf8(FoldPathCase(upper, PathLetterCase::Ignored)), PathToUtf8(lower));
    EXPECT_EQ(PathToUtf8(FoldPathCase(upper, PathLetterCase::Kept)), PathToUtf8(upper));
}

// FoldPathCaseForCompare folds as the platform's default volume does: letter case is ignored on Windows and macOS
// and kept elsewhere.
TEST(PathUtilsTests, FoldPathCaseForCompareFoldsAsThePlatformsDefaultVolume)
{
#if defined(_WIN32) || defined(__APPLE__)
    EXPECT_TRUE(kDefaultVolumeLetterCase == PathLetterCase::Ignored);
    EXPECT_EQ(PathToUtf8(FoldPathCaseForCompare(fs::path("Assets/Enemy.CPP"))), "assets/enemy.cpp");
#else
    EXPECT_TRUE(kDefaultVolumeLetterCase == PathLetterCase::Kept);
    EXPECT_EQ(PathToUtf8(FoldPathCaseForCompare(fs::path("Assets/Enemy.CPP"))), "Assets/Enemy.CPP");
#endif
}

// Two resolved paths keep their letter case, except on Windows, where the folders above a missing file past the path
// limit do not resolve.
TEST(PathUtilsTests, ResolvedPathsKeepLetterCaseExceptOnWindows)
{
#ifdef _WIN32
    EXPECT_TRUE(kResolvedPathLetterCase == PathLetterCase::Ignored);
#else
    EXPECT_TRUE(kResolvedPathLetterCase == PathLetterCase::Kept);
#endif
}

#ifdef _WIN32
// Unpaired UTF-16 units stay distinct after lowering ASCII case, and do not collapse onto U+FFFD.
TEST(PathUtilsTests, FoldPathCaseForCompareKeepsUnpairedUtf16UnitsDistinct)
{
    constexpr wchar_t kFirstHighSurrogate = 0xD800;
    constexpr wchar_t kSecondHighSurrogate = 0xD801;
    constexpr wchar_t kReplacementCharacter = 0xFFFD;

    std::wstring firstName = L"Folder_";
    firstName += kFirstHighSurrogate;
    std::wstring firstLowerName = L"folder_";
    firstLowerName += kFirstHighSurrogate;
    std::wstring secondName = L"Folder_";
    secondName += kSecondHighSurrogate;
    std::wstring replacementName = L"Folder_";
    replacementName += kReplacementCharacter;

    const fs::path first = fs::path(L"C:/Proj") / firstName;
    const fs::path firstBackslash = fs::path(L"C:\\PROJ") / firstName;
    const fs::path firstLower = fs::path(L"c:/proj") / firstLowerName;
    const fs::path second = fs::path(L"C:/Proj") / secondName;
    const fs::path replacement = fs::path(L"C:/Proj") / replacementName;

    const fs::path foldedFirst = FoldPathCaseForCompare(first);
    const fs::path foldedFirstBackslash = FoldPathCaseForCompare(firstBackslash);
    const fs::path foldedSecond = FoldPathCaseForCompare(second);
    const fs::path foldedReplacement = FoldPathCaseForCompare(replacement);

    // Checked via booleans: gtest prints a failed path through the code page, which throws here.
    EXPECT_TRUE(foldedFirst == firstLower);
    EXPECT_TRUE(foldedFirstBackslash == firstLower);
    EXPECT_FALSE(foldedFirst == foldedSecond);
    EXPECT_FALSE(foldedFirst == foldedReplacement);
    EXPECT_FALSE(foldedSecond == foldedReplacement);

    EXPECT_TRUE(RelativePathUnderRoot(FoldPathCaseForCompare(first / L"a.txt"), foldedFirst) == fs::path(L"a.txt"));
    EXPECT_TRUE(RelativePathUnderRoot(FoldPathCaseForCompare(second / L"a.txt"), foldedFirst).empty());
    EXPECT_TRUE(RelativePathUnderRoot(FoldPathCaseForCompare(replacement / L"a.txt"), foldedFirst).empty());
}
#endif

// An authored path that names a drive, a server or nothing, or that walks out of its root, is refused. The root is the
// source root when it holds the folder, else the folder.
TEST(PathUtilsTests, AnAuthoredPathIsRefusedOutsideItsRoot)
{
    const fs::path root("/project/Assets");
    const fs::path folder = root / "UI" / "Menus";
    const fs::path sheet = folder / "a.css";
    for (const char* authored : {"C:x", "C:/x", "c:/x", "//server/x", "", "../../x"})
    {
        SCOPED_TRACE(authored);
        const AuthoredPathJoin join = JoinAuthoredPath(sheet, authored, folder, {});
        EXPECT_TRUE(join.File.empty()) << join.File;
        EXPECT_FALSE(join.Refusal.empty());
    }
    EXPECT_EQ(JoinAuthoredPath(sheet, "../../x", folder, root).File, (root / "x").lexically_normal());
    EXPECT_TRUE(JoinAuthoredPath(sheet, "../../../x", folder, root).File.empty());
    EXPECT_EQ(JoinAuthoredPath(sheet, "/x", folder, root).File, (root / "x").lexically_normal());
    EXPECT_EQ(JoinAuthoredPath(sheet, "/x", folder, fs::path("/elsewhere")).File, (folder / "x").lexically_normal());
}
