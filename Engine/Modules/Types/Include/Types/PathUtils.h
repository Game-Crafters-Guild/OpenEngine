#pragma once

#include "Types/StringUtils.h"

#include <algorithm>
#include <concepts>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{

// `path` spelled relative to `root` when it lies strictly inside `root`, and an
// empty path otherwise: when `root` is empty, when `path` is `root` itself, when
// the relative spelling would walk out through `..`, or when the two share no
// root name. Purely lexical over both paths normalised — neither has to exist —
// and case-sensitive, as std::filesystem::path is. The walk-out test compares
// path elements, not characters, so a name that merely starts with two dots is
// inside, and the test reads the same on every platform whatever
// path::native() is spelled in.
inline std::filesystem::path RelativePathUnderRoot(const std::filesystem::path& path, const std::filesystem::path& root)
{
    if (root.empty())
        return {};
    const std::filesystem::path relative =
        path.lexically_normal().lexically_relative(root.lexically_normal());
    if (relative.empty() || relative == "." || *relative.begin() == "..")
        return {};
    return relative;
}

/// True when the '/'-separated path `text` is `segments` or ends with "/" followed by `segments`.
/// Whole segments only: "Sim/Queue.h" ends with "Queue.h" but "SimQueue.h" does not. Case-sensitive.
inline bool EndsWithPathSegments(std::string_view text, std::string_view segments)
{
    if (!text.ends_with(segments))
        return false;
    return text.size() == segments.size() || text[text.size() - segments.size() - 1] == '/';
}

/// `directory` normalised and without a trailing separator. "<dir>/" and "<dir>" name the same
/// directory, but only the second has the filename and the parent that callers read.
inline std::filesystem::path NormalizeDirectory(const std::filesystem::path& directory)
{
    std::filesystem::path normalized = directory.lexically_normal();
    if (normalized.filename().empty())
        normalized = normalized.parent_path();
    return normalized;
}

/// The backslash, the separator Windows reads beside '/'. Code that keys a path the same way on every platform
/// compares with it; code that splits a path on this platform uses std::filesystem::path::preferred_separator.
inline constexpr char kWindowsPathSeparator = '\\';

/// The path that `utf8`, a UTF-8 string such as a zip entry name or a name from a JSON
/// file, spells. A path built from a std::string reads it in the active code page on
/// Windows, so a non-ASCII name becomes other characters; this reads it as UTF-8 on every
/// platform. On Windows it throws std::system_error when `utf8` is not valid UTF-8; for text
/// that can hold any bytes, such as a line of a user's file, use PathFromUtf8IfValid.
inline std::filesystem::path PathFromUtf8(std::string_view utf8)
{
#if defined(_WIN32)
    return std::filesystem::path(
        std::u8string_view(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
#else
    // The native string holds the UTF-8 bytes as they are: one string of the exact size moves into the path.
    // libc++ appends a char8_t range one unit at a time, so a long name grows in steps.
    return std::filesystem::path(std::string(utf8));
#endif
}

/// The path that PathFromUtf8 gives for `utf8` when it is valid UTF-8 (IsValidUtf8), and nothing otherwise,
/// on every platform. It never throws, so text that can hold any bytes, such as a line of a user's file, can use it.
inline std::optional<std::filesystem::path> PathFromUtf8IfValid(std::string_view utf8)
{
    if (!IsValidUtf8(utf8))
        return std::nullopt;
    return PathFromUtf8(utf8);
}

namespace Detail
{
inline constexpr char16_t kHighSurrogateFirst = 0xD800;
inline constexpr char16_t kLowSurrogateFirst = 0xDC00;
inline constexpr char16_t kLowSurrogateLast = 0xDFFF;
} // namespace Detail

/// The index of the first UTF-16 unit at or after `from` that is half of a surrogate pair with no other half next to
/// it; units.size() when there is none. The standard library's conversion to UTF-8 throws for such a unit. `Unit` is
/// char16_t on every platform, and wchar_t for a native string on Windows.
template <typename Unit>
    requires std::same_as<Unit, char16_t> || std::same_as<Unit, wchar_t>
std::size_t FindUnpairedSurrogate(std::basic_string_view<Unit> units, std::size_t from = 0)
{
    for (std::size_t at = from; at < units.size(); ++at)
    {
        const Unit unit = units[at];
        if (unit < Detail::kHighSurrogateFirst || unit > Detail::kLowSurrogateLast)
            continue;
        const bool pairStarts = unit < Detail::kLowSurrogateFirst && at + 1 < units.size() &&
                                units[at + 1] >= Detail::kLowSurrogateFirst && units[at + 1] <= Detail::kLowSurrogateLast;
        if (!pairStarts)
            return at;
        ++at;
    }
    return units.size();
}

#ifdef _WIN32
namespace Detail
{

inline constexpr wchar_t kReplacementCharacter = 0xFFFD;

// `units` with each half of a surrogate pair that has no other half replaced by U+FFFD, so the standard
// library's conversion to UTF-8 does not throw.
inline std::wstring ReplaceUnpairedSurrogates(std::wstring units)
{
    for (std::size_t at = FindUnpairedSurrogate(std::wstring_view(units)); at != units.size();
         at = FindUnpairedSurrogate(std::wstring_view(units), at + 1))
        units[at] = kReplacementCharacter;
    return units;
}

} // namespace Detail
#endif

namespace Detail
{

// The separators of a path's text: Generic gives '/', Native keeps the separators that the path holds.
enum class PathForm
{
    Generic,
    Native
};

// `path` as UTF-8 in `form`. It never throws. On Windows each half of a surrogate pair with no other half becomes
// U+FFFD first. On macOS and Linux the bytes do not change.
inline std::string PathToUtf8In(const std::filesystem::path& path, PathForm form)
{
#ifdef _WIN32
    // The conversion of the standard library throws for half of a surrogate pair.
    const std::wstring& units = path.native();
    if (FindUnpairedSurrogate(std::wstring_view(units)) != units.size())
        return PathToUtf8In(std::filesystem::path(ReplaceUnpairedSurrogates(units)), form);
#endif
    const std::u8string utf8 = form == PathForm::Generic ? path.generic_u8string() : path.u8string();
    return std::string(utf8.begin(), utf8.end());
}

} // namespace Detail

/// `path` as UTF-8 in its generic form ('/' separators). It never throws; path::string() converts through
/// the code page on Windows and can throw. On Windows each half of a surrogate pair with no other half becomes
/// U+FFFD, so the text can name another path (see HasExactUtf8Form). On macOS and Linux the bytes do not change.
inline std::string PathToUtf8(const std::filesystem::path& path)
{
    return Detail::PathToUtf8In(path, Detail::PathForm::Generic);
}

/// `path` as UTF-8 in its native form. On Windows each backslash stays, where PathToUtf8 gives '/'. Like PathToUtf8,
/// it never throws: on Windows each half of a surrogate pair with no other half becomes U+FFFD. On macOS and Linux
/// the bytes do not change. Use it for text that must follow the native string, such as the input of a stable hash.
inline std::string PathToNativeUtf8(const std::filesystem::path& path)
{
    return Detail::PathToUtf8In(path, Detail::PathForm::Native);
}

/// What JoinAuthoredPath gives: the file that a path names, or why the path is refused.
struct AuthoredPathJoin
{
    /// The file, lexically normal; empty when the path is refused.
    std::filesystem::path File;
    /// Empty when the path is accepted; otherwise one line that names the asset, the path and what to write instead.
    std::string Refusal;
};

/// The file that `authored`, a path written in the asset `asset` (an @import of a stylesheet or the image of a
/// MaterialX document), names when it is joined to `folder`. The path belongs to `sourceRoot`, the root of the asset
/// source that holds the asset, or to `folder` when `sourceRoot` is empty or does not hold `folder`; the file must lie
/// inside that root. A '\' reads as '/'. A full path inside the root stays as it is (a path that the engine wrote). For
/// every caller any other leading '/' means the root, so "/UI/theme.css" names <root>/UI/theme.css.
/// Refused: an empty path, a drive ("C:/x", "C:x"), a server name ("//server/x"), a name that is not UTF-8 and a file
/// outside the root ("../../x" from the root's own folder). A source prefix ("editor:x") is no folder: the caller
/// gives it to the asset source it names. The test is lexical, as RelativePathUnderRoot is: a link inside the root
/// that points out of it is not seen.
inline AuthoredPathJoin JoinAuthoredPath(const std::filesystem::path& asset, std::string_view authored,
                                         const std::filesystem::path& folder,
                                         const std::filesystem::path& sourceRoot)
{
    const auto whole = [](const std::filesystem::path& path) {
        std::error_code error;
        const std::filesystem::path absolute = std::filesystem::absolute(path, error);
        return NormalizeDirectory(error ? path : absolute);
    };
    const auto holds = [](const std::filesystem::path& wholeRoot, const std::filesystem::path& wholePath) {
        return wholePath == wholeRoot || !RelativePathUnderRoot(wholePath, wholeRoot).empty();
    };
    const std::filesystem::path wholeFolder = whole(folder);
    const std::filesystem::path wholeSourceRoot = sourceRoot.empty() ? std::filesystem::path{} : whole(sourceRoot);
    const bool inSource = !sourceRoot.empty() && holds(wholeSourceRoot, wholeFolder);
    const std::filesystem::path& root = inSource ? sourceRoot : folder;
    const std::filesystem::path& wholeRoot = inSource ? wholeSourceRoot : wholeFolder;

    const auto refuse = [&](std::string_view what) {
        const std::string rootText = PathToUtf8(root);
        return AuthoredPathJoin{{},
                                "'" + PathToUtf8(asset) + "' names '" + std::string(authored) + "', " +
                                    std::string(what) + ", so it is not read. Write a path from the folder of '" +
                                    PathToUtf8(asset.filename()) + "', or one that starts with '/' for '" + rootText +
                                    "', that stays inside '" + rootText + "'."};
    };
    std::string text(authored);
    std::replace(text.begin(), text.end(), '\\', '/');
    const std::optional<std::filesystem::path> spelled = PathFromUtf8IfValid(text);
    if (text.empty())
        return refuse("an empty path");
    if (!spelled)
        return refuse("a name that is not UTF-8");
    if (spelled->is_absolute() && holds(wholeRoot, whole(*spelled)))
        return {spelled->lexically_normal(), {}};
    if (text.starts_with("//"))
        return refuse("a server name");
    if (text.size() >= 2 && text[1] == ':' && IsAsciiLetter(text[0]))
        return refuse("a drive");

    std::filesystem::path file;
    if (text.front() == '/')
        file = (root / PathFromUtf8(std::string_view(text).substr(1))).lexically_normal();
    else
        file = (folder / *spelled).lexically_normal();
    if (!holds(wholeRoot, whole(file)) || whole(file) == wholeRoot)
        return refuse("a file outside '" + PathToUtf8(root) + "'");
    return {std::move(file), {}};
}

#ifdef _WIN32
/// The arguments of a wmain after the program name, as UTF-8, for code that reads its arguments as UTF-8 on every
/// platform. A narrow main on Windows gets them in the code page, which cannot spell every name. It never throws:
/// each half of a surrogate pair with no other half becomes U+FFFD. The separators do not change.
inline std::vector<std::string> Utf8Arguments(int argc, wchar_t** argv)
{
    std::vector<std::string> arguments;
    for (int i = 1; i < argc; ++i)
        arguments.push_back(PathToNativeUtf8(std::filesystem::path(argv[i])));
    return arguments;
}
#endif

/// True when PathToUtf8(path) names this same path, so a program that gets the text as the place it
/// writes to writes there. On Windows that is when the name is valid UTF-16. On macOS and Linux the
/// bytes pass unchanged, so it is always true.
inline bool HasExactUtf8Form([[maybe_unused]] const std::filesystem::path& path)
{
#ifdef _WIN32
    const std::wstring& units = path.native();
    return FindUnpairedSurrogate(std::wstring_view(units)) == units.size();
#else
    return true;
#endif
}

/// The extension of `path` with its dot, in ASCII lower case (".png" for "Photo.PNG"), for a
/// compare with a lower-case literal. Only the last extension counts (".gz" for "a.tar.gz"); a
/// name with no extension, such as "Makefile" or ".gitignore", gives an empty string.
inline std::string LowerCaseExtension(const std::filesystem::path& path)
{
    return ToLowerAscii(PathToUtf8(path.extension()));
}

/// The file name of `path` as UTF-8, in ASCII lower case ("tint.glsl" for "Shaders/Tint.GLSL"), for a compare
/// of two file names that ignores the case of ASCII letters. It never throws.
inline std::string LowerCaseFileName(const std::filesystem::path& path)
{
    return ToLowerAscii(PathToUtf8(path.filename()));
}

/// True for a part of a path that Windows opens as a device or renames: a part that ends in a dot or a space, or
/// whose name before its first dot, without trailing spaces, is CON, PRN, AUX, NUL, CONIN$, CONOUT$, COM0-COM9,
/// LPT0-LPT9 or COM/LPT with a superscript 1, 2 or 3, in any ASCII letter case (Win32 file naming rules).
inline bool IsWindowsSpecialPathPart(std::string_view part)
{
    if (!part.empty() && (part.back() == '.' || part.back() == ' '))
        return true;
    std::string_view name = part.substr(0, std::min(part.find('.'), part.size()));
    name = name.substr(0, name.find_last_not_of(' ') + 1);
    for (const std::string_view device : {"con", "prn", "aux", "nul", "conin$", "conout$"})
    {
        if (EqualsIgnoreCase(name, device))
            return true;
    }
    if (name.size() < 4 || (!StartsWithIgnoreCase(name, "com") && !StartsWithIgnoreCase(name, "lpt")))
        return false;
    const std::string_view number = name.substr(3);
    return (number.size() == 1 && number[0] >= '0' && number[0] <= '9') || number == "\xC2\xB9" ||
           number == "\xC2\xB2" || number == "\xC2\xB3";
}

/// True for a relative path with '/' separators, no '\', ':' (a Windows drive), no other character that Windows
/// refuses in a name (< > " | ? * and the control characters, NUL included), and no part that is empty, '.', '..'
/// or IsWindowsSpecialPathPart, such as a file name inside an archive: joined to any root on any platform, it
/// names a file inside that root.
inline bool IsContainedRelativePath(std::string_view path)
{
    // The 8 printable characters, then the 32 control characters 0 to 31 in octal.
    constexpr std::string_view kRefused("\\:<>\"|?*"
                                        "\0\1\2\3\4\5\6\7\10\11\12\13\14\15\16\17"
                                        "\20\21\22\23\24\25\26\27\30\31\32\33\34\35\36\37",
                                        40);
    if (path.empty() || path.front() == '/' || path.find_first_of(kRefused) != std::string_view::npos)
        return false;
    std::size_t start = 0;
    while (true)
    {
        const std::size_t end = std::min(path.find('/', start), path.size());
        const std::string_view part = path.substr(start, end - start);
        if (part.empty() || part == "." || part == ".." || IsWindowsSpecialPathPart(part))
            return false;
        if (end == path.size())
            return true;
        start = end + 1;
    }
}

/// Whether a compare of two paths tells letter cases apart: Kept where two spellings that differ only in letter
/// case name two files, Ignored where they name one.
enum class PathLetterCase
{
    Kept,
    Ignored
};

/// The letter case rule of the platform's default volume: Ignored on Windows and macOS, Kept elsewhere. A volume
/// or a folder of another rule is not seen: a compare that must follow the volume compares the resolved paths
/// (FileSystem::PathAsOnDisk).
inline constexpr PathLetterCase kDefaultVolumeLetterCase =
#if defined(_WIN32) || defined(__APPLE__)
    PathLetterCase::Ignored;
#else
    PathLetterCase::Kept;
#endif

/// The letter case rule of a compare of two resolved paths (FileSystem::PathAsOnDisk), which have the letter case
/// on disk: Kept, except on Windows, where the folders above a missing file past the 260-character limit do not
/// resolve and keep the letter case as written.
inline constexpr PathLetterCase kResolvedPathLetterCase =
#ifdef _WIN32
    PathLetterCase::Ignored;
#else
    PathLetterCase::Kept;
#endif

/// `path` with its ASCII letters in lower case when `letterCase` is Ignored, and unchanged when it is Kept. Native
/// units stay intact, so a name that is not valid UTF-16 keeps its units and never throws.
inline std::filesystem::path FoldPathCase(const std::filesystem::path& path, PathLetterCase letterCase)
{
    if (letterCase == PathLetterCase::Kept)
        return path;
    return std::filesystem::path(ToLowerAscii(path.native()));
}

/// `path` in the form in which two paths compare on this platform's default volume (kDefaultVolumeLetterCase): its
/// ASCII letters in lower case on Windows and macOS, and unchanged elsewhere.
inline std::filesystem::path FoldPathCaseForCompare(const std::filesystem::path& path)
{
    return FoldPathCase(path, kDefaultVolumeLetterCase);
}

} // namespace GameEngine
