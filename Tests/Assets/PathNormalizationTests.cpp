#include <gtest/gtest.h>

#include "AssetCore/PathNormalization.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

using namespace GameEngine::AssetPaths;

TEST(PathNormalization, EmptyInputReturnsEmpty)
{
    EXPECT_EQ(NormalizeForRegistryKey(std::string_view()), "");
    EXPECT_EQ(NormalizeForRegistryKey(std::filesystem::path()), "");
}

TEST(PathNormalization, AsciiCaseFolded)
{
    EXPECT_EQ(NormalizeForRegistryKey("Foo/Bar.PNG"), "foo/bar.png");
    EXPECT_EQ(NormalizeForRegistryKey("ASSETS/Models/Knight.fbx"), "assets/models/knight.fbx");
}

TEST(PathNormalization, BackslashesBecomeForwardSlashes)
{
    EXPECT_EQ(NormalizeForRegistryKey("Foo\\Bar\\Baz.png"), "foo/bar/baz.png");
}

TEST(PathNormalization, MixedSlashesNormalized)
{
    EXPECT_EQ(NormalizeForRegistryKey("Foo/Bar\\Baz.png"), "foo/bar/baz.png");
}

TEST(PathNormalization, RedundantSeparatorsCollapsed)
{
    EXPECT_EQ(NormalizeForRegistryKey("foo//bar///baz.png"), "foo/bar/baz.png");
}

TEST(PathNormalization, DotSegmentsCollapsed)
{
    EXPECT_EQ(NormalizeForRegistryKey("foo/./bar.png"), "foo/bar.png");
    EXPECT_EQ(NormalizeForRegistryKey("foo/bar/../bar.png"), "foo/bar.png");
}

// The map key folds letter case where the platform's default volume ignores it (Windows, macOS) and keeps it
// elsewhere. The expectation is fixed per platform, not read from kDefaultVolumeLetterCase, so a change of the rule
// is red.
TEST(PathNormalization, RegistryMapKeyFoldsLetterCaseOnlyWhereThePlatformsDefaultVolumeIgnoresIt)
{
    const std::filesystem::path mixedCase = "Assets//Textures/./Old/../Stone.PNG";
    const std::filesystem::path lowerCase = "assets/textures/stone.png";
#if defined(_WIN32) || defined(__APPLE__)
    EXPECT_EQ(NormalizeForRegistryMap(mixedCase).generic_string(), "assets/textures/stone.png");
    EXPECT_EQ(NormalizeForRegistryMap(lowerCase).generic_string(), "assets/textures/stone.png");
#else
    EXPECT_EQ(NormalizeForRegistryMap(mixedCase).generic_string(), "Assets/Textures/Stone.PNG");
    EXPECT_EQ(NormalizeForRegistryMap(lowerCase).generic_string(), "assets/textures/stone.png");
#endif
}

// The path map key of a relative path is the map key of the path made absolute against the current folder; an
// absolute path keeps its folders, and an empty path stays empty.
TEST(PathNormalization, PathForMapIsTheMapKeyOfThePathMadeAbsolute)
{
    const std::filesystem::path relative = "Assets/Textures/Stone.PNG";
    const std::filesystem::path absolute = std::filesystem::current_path() / relative;
    EXPECT_TRUE(NormalizePathForMap(relative).is_absolute());
    EXPECT_EQ(NormalizePathForMap(relative), NormalizeForRegistryMap(absolute));
    EXPECT_EQ(NormalizePathForMap(absolute), NormalizeForRegistryMap(absolute));
    EXPECT_TRUE(NormalizePathForMap({}).empty());
}

TEST(PathNormalization, IsIdempotent)
{
    const std::string raw = "Foo\\Bar/BAZ.PNG";
    const std::string once = NormalizeForRegistryKey(raw);
    const std::string twice = NormalizeForRegistryKey(once);
    EXPECT_EQ(once, twice);
}

// FoldStorePathKey is the asset store's row-identity key. It skips the
// fs::path round-trip NormalizeForRegistryKey does, so the two can only stay
// interchangeable if they are pinned against each other over the shapes store
// paths actually take: CanonicalizeStorePath output — relative, forward
// slashes, lexically normal. Drift here forks asset identity.

TEST(PathNormalization, FoldStorePathKeyMatchesRegistryKeyOverStorePathShapes)
{
    const char* kStorePaths[] = {
        "Models/Planes/AircoDH2/scene.gltf",
        "models/planes/aircodh2/scene.gltf",
        "MODELS/PLANES/AIRCODH2/SCENE.GLTF",
        "Scenes/Lanscape.scene",
        "RenderPipelines/ForwardPlus_DebugOverlay.rendergraph",
        "a.png",
        "Models/Planes/AircoDH2/Materials/DefaultWhite_interior.png.material",
        "Übung/Straße/Café.png",       // non-ASCII: casefold + NFC path
        "Модели/Щит.png", // Cyrillic
    };
    for (const char* p : kStorePaths)
    {
        EXPECT_EQ(FoldStorePathKey(p), NormalizeForRegistryKey(p)) << "input: " << p;
    }
    EXPECT_EQ(FoldStorePathKey(std::string_view()), "");
}

// The stack key writer and NormalizeForRegistryKey must give the same key for each path that the writer accepts.
TEST(PathNormalization, TryWriteNormalPathKeyMatchesRegistryKeyOrRefuses)
{
    const std::filesystem::path root = std::filesystem::temp_directory_path().root_path();
    std::array<char, 64> buffer;
    for (const char* tail : {"Models/Example.FBX", "a/b.c..d/e.png", "x"})
    {
        const std::filesystem::path path = root / tail;
        EXPECT_EQ(TryWriteNormalPathKey(path, true, buffer), NormalizeForRegistryKey(path)) << tail;
        const std::u8string generic = path.generic_u8string();
        EXPECT_EQ(TryWriteNormalPathKey(path, false, buffer),
                  std::string_view(reinterpret_cast<const char*>(generic.data()), generic.size()))
            << tail;
    }
    for (const char* tail : {"a//b", "a/./b", "a/../b", "a/"})
    {
        EXPECT_TRUE(TryWriteNormalPathKey(root / tail, true, buffer).empty()) << tail;
    }
    // Names built from UTF-8 so that Windows gets the same wide units. U+0141 has the low byte of 'A'.
    EXPECT_TRUE(TryWriteNormalPathKey(root / std::filesystem::path(u8"Café.png"), true, buffer).empty());
    EXPECT_TRUE(TryWriteNormalPathKey(root / std::filesystem::path(u8"Ł.png"), true, buffer).empty());
    EXPECT_TRUE(TryWriteNormalPathKey("a/b", true, buffer).empty());
    EXPECT_TRUE(TryWriteNormalPathKey(root / std::string(buffer.size(), 'a'), true, buffer).empty());
}

namespace
{
// The key of `input` by the path round trip: the case-folded input with '/' separators, then lexically_normal over
// the UTF-8 path.
std::string RoundTripKey(std::string_view input)
{
    std::string folded = CaseFoldUtf8(input);
    std::replace(folded.begin(), folded.end(), GameEngine::kWindowsPathSeparator, '/');
    return GameEngine::PathToUtf8(GameEngine::PathFromUtf8(folded).lexically_normal());
}

// Keys in registry form and keys that are not: dot segments, doubled and trailing separators, backslashes, case,
// drive and server roots, non-ASCII names, folds that end in ASCII, and the empty key.
constexpr std::string_view kKeyInputs[] = {
    "",
    "a.png",
    "Assets/Prefabs/Characters/Knight/Knight_Armored.prefab",
    "/Users/Dev/Project/Assets/Materials/Stone_Wall.material",
    "C:/Dev/Project/Assets/Materials/Stone.material",
    "C:\\Dev\\Project\\Assets\\Stone.material",
    "Foo\\Bar/BAZ.PNG",
    "a..b/c.d/...",
    ".hidden/a./..b/b..",
    " a /b c/ d.png",
    "c:",
    "C:Relative/x.png",
    "c:./a.png",
    "c:.",
    "c:../a.png",
    "c:..",
    "/c:./a.png",
    "\\\\Server\\Share\\a.png",
    "//server/share/a.png",
    "//?/c:/a.png",
    "/?\?/c:/a.png", // An NT root name of Windows. The escaped '?' stops the trigraph warning.
    ".",
    "..",
    "/",
    "//",
    "./a.png",
    "a/./b.png",
    "a/../b.png",
    "../a.png",
    "/../a.png",
    "a/b/..",
    "a/b/.",
    "a\\..\\b.png",
    "a//b.png",
    "a///b.png",
    "//a.png",
    "a/b/",
    "a/b//",
    "a\\b\\",
    "Café/Übung.png",
    "CAFE\xCC\x81/Foo.PNG",
    "Модели/Щит.png",
    "Stra\xC3\x9F" "e/A.png",     // U+00DF folds to "ss", so the folded key is ASCII.
    "\xEF\xAC\x81le.png",         // U+FB01 folds to "fi".
    "\xE2\x84\xAA" "elvin/x.png", // U+212A KELVIN SIGN folds to "k".
    "Café/../x.png",
    "Café//x.png",
};
} // namespace

// Each key equals the key of the path round trip, for the string overload and the filesystem path overload.
TEST(PathNormalization, RegistryKeyEqualsThePathRoundTripOfItsFold)
{
    // A name far longer than every short-string buffer.
    constexpr size_t kLongNameLength = 300;
    const std::string longKey = std::string(kLongNameLength, 'A') + "/b.png";
    std::vector<std::string_view> inputs(std::begin(kKeyInputs), std::end(kKeyInputs));
    inputs.push_back(longKey);
    for (const std::string_view input : inputs)
    {
        EXPECT_EQ(NormalizeForRegistryKey(input), RoundTripKey(input)) << input;
        const std::filesystem::path path = GameEngine::PathFromUtf8(input);
        EXPECT_EQ(NormalizeForRegistryKey(path), RoundTripKey(GameEngine::PathToUtf8(path))) << input;
    }
}

// A key in registry form once case-folded asks for one memory request, its own string: no path round trip.
TEST(PathNormalization, KeyOfANormalPathAsksOnlyForItsOwnString)
{
    // Longer than the short-string buffer of every standard library, so the key's own string is one request.
    constexpr std::string_view kInput = "Assets/Prefabs/Characters/Knight/Knight_Armored.prefab";
    std::string key;
    std::uint64_t requests = 0;
    {
        GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        key = NormalizeForRegistryKey(kInput);
        requests = scope.Count();
    }
    EXPECT_EQ(key, "assets/prefabs/characters/knight/knight_armored.prefab");
    if (!GameEngine::Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << GameEngine::Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(requests, 1u);
}

// The key of a filesystem path reads the path's own UTF-8 units where the path holds them.
TEST(PathNormalization, KeyOfANormalFilesystemPathAsksOnlyForItsOwnString)
{
#if defined(_WIN32)
    GTEST_SKIP() << "A Windows path converts its wide units to UTF-8 first, and that conversion asks for memory.";
#else
    const std::filesystem::path path("Assets/Prefabs/Characters/Knight/Knight_Armored.prefab");
    std::string key;
    std::uint64_t requests = 0;
    {
        GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        key = NormalizeForRegistryKey(path);
        requests = scope.Count();
    }
    EXPECT_EQ(key, "assets/prefabs/characters/knight/knight_armored.prefab");
    EXPECT_EQ(requests, 1u);
#endif
}

namespace
{
// The element walk that the function takes for every input outside its fast path, built from public parts. The
// parity test pins TryMakeCanonicalRelativePath to it.
bool ElementWalkCanonicalRelativePath(const std::filesystem::path& assetRoot,
                                      const std::filesystem::path& assetPath,
                                      std::string& outCanonical)
{
    outCanonical.clear();
    if (assetRoot.empty() || assetPath.empty())
        return false;
    std::error_code ec;
    const std::filesystem::path absRoot =
        (assetRoot.is_absolute() ? assetRoot : std::filesystem::absolute(assetRoot, ec)).lexically_normal();
    const std::filesystem::path absPath =
        (assetPath.is_absolute() ? assetPath : std::filesystem::absolute(assetPath, ec)).lexically_normal();
    auto elementKey = [](const std::filesystem::path& element) {
        const std::u8string u8 = element.generic_u8string();
        return FoldStorePathKey(std::string_view(reinterpret_cast<const char*>(u8.data()), u8.size()));
    };
    auto rootIt = absRoot.begin();
    auto pathIt = absPath.begin();
    for (; rootIt != absRoot.end(); ++rootIt)
    {
        if (rootIt->empty())
            continue;
        if (pathIt == absPath.end() || elementKey(*rootIt) != elementKey(*pathIt))
            return false;
        ++pathIt;
    }
    for (; pathIt != absPath.end(); ++pathIt)
    {
        if (pathIt->empty())
            continue;
        const std::u8string u8 = pathIt->generic_u8string();
        if (!outCanonical.empty())
            outCanonical += '/';
        outCanonical.append(reinterpret_cast<const char*>(u8.data()), u8.size());
    }
    outCanonical = CanonicalizeStorePath(std::move(outCanonical));
    return !outCanonical.empty();
}

// Roots below the root of the temporary folder's drive: case, a trailing separator, dot segments, a backslash, names
// that are not ASCII in both Unicode forms, a parent of the usual root, and the drive's root itself.
constexpr std::string_view kRootTails[] = {
    "proj/Assets",
    "PROJ/assets",
    "proj/Assets/",
    "proj/./Assets",
    "proj/x/../Assets",
    "proj\\Assets",
    "proj/Café",
    "proj/Cafe\xCC\x81",
    "proj",
    "",
};

// Paths below the same root: registry keys and on-disk spellings, the root itself, siblings whose names start with
// the root's, dot segments, doubled and trailing separators, backslashes, names that are not ASCII, and odd names.
constexpr std::string_view kPathTails[] = {
    "proj/Assets/Prefabs/Characters/Knight/Knight_Armored.prefab",
    "proj/assets/Textures/A.png",
    "PROJ/ASSETS/X",
    "proj/Assets",
    "proj/Assets/",
    "proj/AssetsX/a.png",
    "proj/Asset/a.png",
    "proj/Assets/a/../b.png",
    "proj/Assets/./b.png",
    "proj/Assets//b.png",
    "proj/Assets/b/",
    "proj/Assets/../x.png",
    "proj/Assets/a/..",
    "proj\\Assets\\a.png",
    "proj/Assets\\a\\b.png",
    "proj/Assets/Café.png",
    "proj/Assets/Cafe\xCC\x81.png",
    "proj/Café/x.png",
    "proj/Cafe\xCC\x81/x.png",
    "proj/CAF\xC3\x89/x.png",
    "proj/Assets/c:/x.png",
    "proj/Assets/.hidden/a..b/c.",
    "proj/Assets/ a /b c.png",
    "proj/Assets/Модели/Щит.png",
    "proj/Assets/Stra\xC3\x9F" "e.png",
    "proj/x/../Assets/a.png",
    "proj/a.png",
    "",
};

// Pairs spelled as given. On Windows the drive, server and NT forms are absolute; on macOS and Linux they are
// relative names, which the function makes absolute from the working folder.
constexpr std::pair<std::string_view, std::string_view> kLiteralPairs[] = {
    {"C:\\proj\\Assets", "C:\\proj\\Assets\\a.png"},
    {"C:/proj/Assets", "c:/proj/assets/Textures/A.png"},
    {"c:/proj/assets", "C:\\PROJ\\Assets\\b.png"},
    {"C:/proj/Assets/", "C:/proj/Assets/a.png"},
    {"C:/proj/Assets", "C:/proj/AssetsX/a.png"},
    {"C:/proj/Assets", "D:/proj/Assets/a.png"},
    {"C:/proj/Assets", "C:/proj/Assets/../Assets/a.png"},
    {"C:/", "C:/a.png"},
    {"C:", "C:a.png"},
    {"C:proj", "C:proj/a.png"},
    {"C:/Projekt/Übung", "c:/projekt/übung/A.png"},
    {"\\\\server\\share\\Assets", "\\\\server\\share\\Assets\\a.png"},
    {"//server/share/Assets", "//server/share/Assets/a.png"},
    {"//server/share/Assets", "//SERVER/share/assets/a.png"},
    {"//?/C:/proj", "//?/C:/proj/a.png"},
    {"Assets", "Assets/a.png"},
    {"proj/Assets", "x.png"},
    {"/", "/a.png"},
    {"", "a.png"},
    {"a", ""},
};
} // namespace

// The result and the answer equal those of the element walk for every pair of root and path.
TEST(PathNormalization, CanonicalRelativePathEqualsTheElementWalk)
{
    const std::string drive = GameEngine::PathToUtf8(std::filesystem::temp_directory_path().root_path());
    // Names far longer than every short-string buffer, and one longer than the stack buffer of the fast path.
    constexpr size_t kLongNameLength = 300;
    constexpr size_t kOverlongNameLength = 2000;
    std::vector<std::pair<std::string, std::string>> pairs;
    for (const std::string_view rootTail : kRootTails)
    {
        for (const std::string_view pathTail : kPathTails)
            pairs.emplace_back(drive + std::string(rootTail), drive + std::string(pathTail));
    }
    for (const auto& [root, path] : kLiteralPairs)
        pairs.emplace_back(std::string(root), std::string(path));
    for (const size_t length : {kLongNameLength, kOverlongNameLength})
    {
        const std::string name(length, 'a');
        pairs.emplace_back(drive + "proj/Assets", drive + "proj/Assets/" + name + "/b.png");
        pairs.emplace_back(drive + name, drive + name + "/b.png");
    }
    for (const auto& [root, path] : pairs)
    {
        const std::filesystem::path rootPath = GameEngine::PathFromUtf8(root);
        const std::filesystem::path assetPath = GameEngine::PathFromUtf8(path);
        std::string expected = "stale";
        std::string actual = "stale";
        const bool expectedMade = ElementWalkCanonicalRelativePath(rootPath, assetPath, expected);
        EXPECT_EQ(TryMakeCanonicalRelativePath(rootPath, assetPath, actual), expectedMade) << root << " | " << path;
        EXPECT_EQ(actual, expected) << root << " | " << path;
    }
}

// A path under the root whose relative part is already canonical asks for one memory request, the returned string,
// and for none when the caller's string has the room. A path outside the root asks for none.
TEST(PathNormalization, CanonicalRelativePathOfANormalPathAsksOnlyForItsOwnString)
{
    if (!GameEngine::Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << GameEngine::Memory::Testing::kEngineAllocationsNotCounted;
    const std::filesystem::path drive = std::filesystem::temp_directory_path().root_path();
    const std::filesystem::path root = drive / "Users/Dev/Project/Assets";
    // A registry key, in lower case. Its relative part is longer than the short-string buffer of every standard library.
    const std::filesystem::path path = drive / "users/dev/project/assets/prefabs/characters/knight/knight_armored.prefab";
    std::string relative;
    for (const std::uint64_t bound : {1u, 0u})
    {
        bool made = false;
        std::uint64_t requests = 0;
        {
            GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
            made = TryMakeCanonicalRelativePath(root, path, relative);
            requests = scope.Count();
        }
        EXPECT_TRUE(made);
        EXPECT_EQ(relative, "prefabs/characters/knight/knight_armored.prefab");
        // The first call fills an empty string; the second call reuses the room of the first.
        EXPECT_EQ(requests, bound);
    }

    // A normal path outside the root is refused by its key, with no element walk and no request.
    const std::filesystem::path outside = drive / "users/dev/other/x.png";
    bool made = true;
    std::uint64_t requests = 0;
    {
        GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        made = TryMakeCanonicalRelativePath(root, outside, relative);
        requests = scope.Count();
    }
    EXPECT_FALSE(made);
    EXPECT_EQ(requests, 0u);
}

TEST(PathNormalization, FoldStorePathKeyIsIdempotentAndCaseBlind)
{
    const std::string once = FoldStorePathKey("Foo\\Bar/BAZ.PNG");
    EXPECT_EQ(once, "foo/bar/baz.png");
    EXPECT_EQ(FoldStorePathKey(once), once);
    EXPECT_EQ(FoldStorePathKey("foo/bar/baz.png"), FoldStorePathKey("FOO/BAR/BAZ.PNG"));
}

// Cross-platform Unicode tests. Two contributors on different OSes (or
// different shell encodings) must produce the same canonical form for the
// same logical path so derived GUIDs match.

TEST(PathNormalization, NfdAndNfcNormalizeToSameForm)
{
    // U+00E9 (LATIN SMALL LETTER E WITH ACUTE, NFC, 2 bytes UTF-8 0xC3 0xA9)
    const std::string nfc = "caf\xC3\xA9/foo.png";

    // Same character in NFD: U+0065 + U+0301 (e + combining acute, 3 bytes)
    const std::string nfd = "cafe\xCC\x81/foo.png";

    EXPECT_EQ(NormalizeForRegistryKey(nfc), NormalizeForRegistryKey(nfd))
        << "NFD and NFC must produce identical canonical paths so a project "
           "authored on macOS-NFD resolves identically on Windows-NFC.";
}

TEST(PathNormalization, MixedCaseNfdYieldsExactNfcCasefoldedBytes)
{
    // Uppercase NFD input: "CAFE" + U+0301 (combining acute) + "/Foo.PNG".
    // Case fold maps E to e during decomposition, then composition produces
    // U+00E9 (UTF-8 0xC3 0xA9). Pins the exact canonical output bytes — an
    // equality-of-two-inputs test alone cannot catch a transform that
    // degrades both sides the same way.
    EXPECT_EQ(NormalizeForRegistryKey("CAFE\xCC\x81/Foo.PNG"), "caf\xC3\xA9/foo.png");
}

TEST(PathNormalization, CyrillicCaseFolded)
{
    // U+0410 (CYRILLIC CAPITAL LETTER A) folded to U+0430 (CYRILLIC SMALL LETTER A)
    // UTF-8: 0xD0 0x90 -> 0xD0 0xB0
    const std::string upper = "\xD0\x90.fbx";
    const std::string lower = "\xD0\xB0.fbx";
    EXPECT_EQ(NormalizeForRegistryKey(upper), NormalizeForRegistryKey(lower));
}

TEST(PathNormalization, GermanSharpSCaseFoldsToDoubleS)
{
    // U+00DF (LATIN SMALL LETTER SHARP S) case-folds to "ss" under simple Unicode case folding.
    // This ensures user-authored asset paths with German characters resolve identically to
    // the lowercase ASCII equivalent that other contributors might type.
    // Split the literal so 'e' isn't absorbed into the \x9F hex escape.
    EXPECT_EQ(NormalizeForRegistryKey("Stra\xC3\x9F" "e.fbx"), NormalizeForRegistryKey("strasse.fbx"));
}

TEST(PathNormalization, NonAsciiNotMangled)
{
    // Character should be preserved through the pipeline (just case-folded), not stripped.
    const std::string path = "\xD0\xBF\xD0\xB0\xD0\xBF\xD0\xBA\xD0\xB0/foo.png"; // "папка/foo.png"
    const std::string canonical = NormalizeForRegistryKey(path);
    EXPECT_FALSE(canonical.empty());
    EXPECT_NE(canonical.find("foo.png"), std::string::npos);
}

TEST(PathNormalization, FilesystemPathOverloadAgreesWithStringOverload)
{
    const std::string raw = "Foo/Bar.png";
    EXPECT_EQ(NormalizeForRegistryKey(raw),
              NormalizeForRegistryKey(std::filesystem::path(raw)));
}

TEST(PathNormalization, NonAsciiPathSurvivesFilesystemRoundTrip)
{
    // Regression guard: on Windows, constructing std::filesystem::path from a
    // narrow byte string interprets the bytes via the active code page rather
    // than UTF-8 — which would mojibake non-ASCII paths and break the
    // cross-platform GUID-determinism contract. The string overload must build
    // the path from char8_t* explicitly so the same UTF-8 bytes always yield
    // the same canonical key regardless of host ACP.
    //
    // U+00E9 LATIN SMALL LETTER E WITH ACUTE (UTF-8: 0xC3 0xA9)
    const std::string utf8 = "caf\xC3\xA9/icon.png";

    // Build path from explicit UTF-8 (C++20 char8_t overload) — guaranteed UTF-8.
    const auto* u8data = reinterpret_cast<const char8_t*>(utf8.data());
    const std::filesystem::path utf8Path(u8data, u8data + utf8.size());

    // String overload (which we just hardened) and explicit-UTF-8 path overload
    // must agree byte-for-byte.
    EXPECT_EQ(NormalizeForRegistryKey(utf8),
              NormalizeForRegistryKey(utf8Path));

    // And the result must still contain a valid UTF-8 representation of "café"
    // (NFC composed; the case fold leaves lowercase letters unchanged).
    const std::string canonical = NormalizeForRegistryKey(utf8);
    EXPECT_NE(canonical.find("\xC3\xA9"), std::string::npos)
        << "Non-ASCII byte sequence was dropped or mojibake'd during filesystem round-trip.";
}

TEST(PathNormalization, ARowKeepsItsPathUnlessItIsAnotherFileOrOnlyTheKey)
{
    const bool hasLetterCase = GameEngine::kDefaultVolumeLetterCase == GameEngine::PathLetterCase::Kept;
    EXPECT_TRUE(RowKeepsItsPath("Sounds/Bell.txt", "Sounds/Bell.txt"));
    EXPECT_TRUE(RowKeepsItsPath("sounds/bell.txt", "sounds/bell.txt")) << "a file that has no capital letters";
    EXPECT_EQ(RowKeepsItsPath("sounds/Bell.txt", "Sounds/Bell.txt"), !hasLetterCase);
    EXPECT_EQ(RowKeepsItsPath("Sounds/Bell.txt", "sounds/bell.txt"), !hasLetterCase);
    EXPECT_FALSE(RowKeepsItsPath("sounds/bell.txt", "Sounds/Bell.txt")) << "only the key";
    EXPECT_FALSE(RowKeepsItsPath("Sounds/Horn.txt", "Sounds/Bell.txt"));
    EXPECT_FALSE(RowKeepsItsPath("", "Sounds/Bell.txt"));
    EXPECT_EQ(RowKeepsItsPath("\xC3\x89tage/Bell.txt", "\xC3\xA9tage/Bell.txt"), !hasLetterCase);
#ifdef _WIN32
    EXPECT_FALSE(RowKeepsItsPath("Strasse.txt", "Stra\xC3\x9F" "e.txt")) << "two files with one key";
    EXPECT_FALSE(RowKeepsItsPath("STRA\xE1\xBA\x9E" "E.txt", "Stra\xC3\x9F" "e.txt")) << "the two sharp s";
    EXPECT_FALSE(RowKeepsItsPath("E\xCC\x81tage.txt", "\xC3\x89tage.txt")) << "the accent as a sign of its own";
#endif
}

// ----------------------------------------------------------------------------
// StorePathParentDir — the dir-gate key for the warm reconcile pass.
//
// The reconcile pass extracts each record's parent directory to probe the
// source snapshot's per-directory mtime rows. Those rows are keyed by
// std::filesystem::path::parent_path().generic_string() (AssetRegistry's
// snapshot writer), so the string-level extraction has to agree with it
// exactly over the canonical store-path form or the gate silently stops
// hitting. These tests are that agreement, checked against the real
// parent_path() rather than a hand-written expectation.
// ----------------------------------------------------------------------------
TEST(PathNormalization, StorePathParentDirMatchesParentPathOverCanonicalForm)
{
    // Inputs are written the way callers hand them in; each is put through
    // CanonicalizeStorePath first, exactly as the store does on upsert and
    // on load, so the comparison runs over the canonical domain the
    // extraction documents.
    const char* rawInputs[] = {
        "asset.png",
        "dir/asset.png",
        "a/b/c/asset.png",
        "Models\\Knight\\body.fbx",
        "./Textures/albedo.png",
        "dir.v2/asset.png",
        "dir/LICENSE",
        "Assets/Materials/stone.material",
        "caf\xC3\xA9/icon.png",
        "a/b/",
    };

    for (const char* raw : rawInputs)
    {
        const std::string canonical = CanonicalizeStorePath(raw);
        const std::string expected =
            std::filesystem::path(canonical).parent_path().generic_string();
        EXPECT_EQ(std::string(StorePathParentDir(canonical)), expected)
            << "raw input: " << raw << " canonical: " << canonical;
    }
}

TEST(PathNormalization, StorePathParentDirHasNoParentWithoutASeparator)
{
    // No separator means no parent directory. The reconcile gate treats an
    // empty key as "no snapshot row", which falls through to the existence
    // check — the conservative direction.
    EXPECT_TRUE(StorePathParentDir("asset.png").empty());
    EXPECT_TRUE(StorePathParentDir("").empty());
}

TEST(PathNormalization, StorePathParentDirViewsTheInput)
{
    // The result is a view into the caller's string, which is the point:
    // the per-record probe allocates nothing.
    const std::string canonical = "a/b/asset.png";
    const std::string_view parent = StorePathParentDir(canonical);
    EXPECT_EQ(parent, "a/b");
    EXPECT_EQ(parent.data(), canonical.data());
}

// ----------------------------------------------------------------------------
// NormalizeMountRoot — the path-domain counterpart to NormalizeForRegistryKey.
//
// A mount root is opened, so it must keep the spelling that exists on disk.
// These tests pin the two functions apart: the key folds, the root does not.
// ----------------------------------------------------------------------------
TEST(PathNormalization, MountRootKeepsOnDiskCase)
{
    const std::filesystem::path root = std::filesystem::current_path() / "Dev" / "MyProject" / "Assets";
    EXPECT_EQ(NormalizeMountRoot(root), root.lexically_normal());
}

TEST(PathNormalization, MountRootKeepsCharactersWhoseFoldChangesLength)
{
    // U+00DF folds to "ss", so the key is a different string of a different
    // length. Opening that key names a directory that does not exist — the
    // root has to come through byte-identical.
    const std::string utf8 = "Stra\xC3\x9F" "e1307";
    const auto* u8data = reinterpret_cast<const char8_t*>(utf8.data());
    const std::filesystem::path leaf(u8data, u8data + utf8.size());
    const std::filesystem::path root = std::filesystem::current_path() / leaf / "Assets";

    const std::filesystem::path normalized = NormalizeMountRoot(root);
    EXPECT_EQ(normalized, root.lexically_normal());
    EXPECT_EQ(normalized.parent_path().filename(), leaf);

    // And the key for the same root really does differ in length, so the two
    // functions are not interchangeable.
    const std::string key = NormalizeForRegistryKey(root);
    EXPECT_NE(key.find("strasse1307"), std::string::npos);
    EXPECT_EQ(key.find("stra\xC3\x9F" "e1307"), std::string::npos);
}

TEST(PathNormalization, MountRootTrimsTrailingSeparatorAndDotSegments)
{
    const std::filesystem::path base = std::filesystem::current_path() / "Proj";
    EXPECT_EQ(NormalizeMountRoot(base / "Assets" / ""), (base / "Assets").lexically_normal());
    EXPECT_EQ(NormalizeMountRoot(base / "Assets" / "." ), (base / "Assets").lexically_normal());
    EXPECT_EQ(NormalizeMountRoot(base / "Assets" / "Sub" / ".."), (base / "Assets").lexically_normal());
    EXPECT_FALSE(NormalizeMountRoot(base / "Assets" / "").filename().empty());
}

TEST(PathNormalization, MountRootMakesRelativeInputAbsolute)
{
    const std::filesystem::path normalized = NormalizeMountRoot("Assets");
    EXPECT_TRUE(normalized.is_absolute());
    EXPECT_EQ(normalized, (std::filesystem::current_path() / "Assets").lexically_normal());
}

TEST(PathNormalization, MountRootEmptyStaysEmpty)
{
    EXPECT_TRUE(NormalizeMountRoot(std::filesystem::path()).empty());
}
