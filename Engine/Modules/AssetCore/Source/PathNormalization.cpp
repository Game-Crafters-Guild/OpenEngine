#include "AssetCore/PathNormalization.h"

#include "Platform/WindowsNameOrder.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <optional>
#include <system_error>
#include <type_traits>
#include <vector>
#include <utf8proc.h>

namespace GameEngine::AssetPaths
{

namespace
{

// NFC + Unicode case fold as a caller-allocated two-phase conversion:
// utf8proc_decompose to size and fill an engine-owned codepoint buffer, then
// utf8proc_reencode in place. utf8proc.dll must never allocate a buffer this
// module frees — allocator handoff across the DLL boundary is the
// RtlValidateHeap cross-CRT trap documented in cmake/OutputLayout.cmake.
// On invalid UTF-8, returns the input unchanged so we degrade gracefully
// rather than silently dropping characters.
std::string Utf8NfcCasefold(std::string_view input)
{
    if (input.empty())
        return std::string();

    const auto* src = reinterpret_cast<const utf8proc_uint8_t*>(input.data());
    const auto srcLen = static_cast<utf8proc_ssize_t>(input.size());
    constexpr auto kOptions =
        static_cast<utf8proc_option_t>(UTF8PROC_STABLE | UTF8PROC_COMPOSE | UTF8PROC_CASEFOLD);

    const utf8proc_ssize_t needed = utf8proc_decompose(src, srcLen, nullptr, 0, kOptions);
    if (needed < 0)
        return std::string(input);

    // One extra element so the buffer exceeds the codepoint data by at least
    // one byte — utf8proc_reencode requires the slack for its NUL terminator.
    std::vector<utf8proc_int32_t> buffer(static_cast<size_t>(needed) + 1);
    const utf8proc_ssize_t decomposed = utf8proc_decompose(src, srcLen, buffer.data(), needed, kOptions);
    if (decomposed < 0 || decomposed != needed)
        return std::string(input);

    const utf8proc_ssize_t outLen = utf8proc_reencode(buffer.data(), decomposed, kOptions);
    if (outLen < 0)
        return std::string(input);

    return std::string(reinterpret_cast<const char*>(buffer.data()), static_cast<size_t>(outLen));
}

// Convert backslashes to forward slashes in-place. Path separators are
// part of the canonical form so cross-platform paths hash identically.
void NormalizeSeparators(std::string& s)
{
    std::replace(s.begin(), s.end(), kWindowsPathSeparator, '/');
}

// The first code unit that is not ASCII. A key folds the units below it here and gives the rest to utf8proc.
constexpr int kFirstNonAsciiUnit = 0x80;

// Fold one ASCII unit of a key: a backslash becomes '/', and A to Z become lower case when `foldCase` is true.
char FoldKeyUnit(char c, bool foldCase)
{
    if (c == kWindowsPathSeparator)
        return '/';
    if (foldCase && c >= 'A' && c <= 'Z')
        return static_cast<char>(c + ('a' - 'A'));
    return c;
}

// True when a path segment is a name: not empty, not "." and not "..".
bool IsNameSegment(std::string_view segment)
{
    return !segment.empty() && segment != "." && segment != "..";
}

// The length of a drive such as "c:" at the start of a key. Windows reads it as a root name, so "c:./a" has a "."
// segment there, which lexically_normal removes.
constexpr size_t kDriveRootLength = 2;

// True when `path` starts with a drive such as "c:".
bool StartsWithDrive(std::string_view path)
{
    return path.size() >= kDriveRootLength && std::isalpha(static_cast<unsigned char>(path[0])) && path[1] == ':';
}

// True when `key`, with '/' separators, is ASCII and lexically normal on every platform, so lexically_normal() and
// the UTF-8 round trip give it back unchanged. A drive, a '/', or both in that order can come first; each segment is
// a name.
bool IsNormalAsciiKey(std::string_view key)
{
    for (char unit : key)
    {
        if (static_cast<unsigned char>(unit) >= kFirstNonAsciiUnit)
            return false;
    }
    if (StartsWithDrive(key))
        key.remove_prefix(kDriveRootLength);
    if (!key.empty() && key.front() == '/')
        key.remove_prefix(1);
    while (true)
    {
        const size_t separator = key.find('/');
        if (!IsNameSegment(key.substr(0, separator)))
            return false;
        if (separator == std::string_view::npos)
            return true;
        key.remove_prefix(separator + 1);
    }
}

// Case-fold + separator-normalize, without any lexical path processing.
//
// F.12 ASCII fast path: for ASCII-only inputs (the overwhelming common case
// for filesystem paths), NFC is identity and Unicode case fold is equivalent
// to ASCII `tolower`. The full utf8proc pipeline's table lookups + alloc cost
// ~5-10μs per call; this single-pass casefold+slash-normalize is ~100ns. At
// 50K records during PopulateHotCachesFromSource on Windows, this is the
// difference between ~75ms of populate cost and ~5ms.
//
// Detection is one branch per byte in the same pass that does the
// transformation, so non-ASCII paths pay a cheap walk over the prefix before
// falling through to the full utf8proc path.
std::string FoldAndNormalizeSeparators(std::string_view input)
{
    std::string folded;
    folded.reserve(input.size());
    for (char c : input)
    {
        if (static_cast<unsigned char>(c) >= kFirstNonAsciiUnit)
        {
            folded = Utf8NfcCasefold(input);
            NormalizeSeparators(folded);
            return folded;
        }
        folded.push_back(FoldKeyUnit(c, true));
    }
    return folded;
}

// The room of each stack key of the canonical relative path. A longer root or path takes the element walk.
constexpr size_t kStackPathKeyLength = 512;

// True when the normal ASCII key `path` is strictly inside the normal ASCII key `lowerCaseRoot`: the first units of
// `path` in lower case are `lowerCaseRoot`, and a '/' comes after them.
bool IsInsideNormalRoot(std::string_view lowerCaseRoot, std::string_view path)
{
    if (path.size() <= lowerCaseRoot.size() || path[lowerCaseRoot.size()] != '/')
        return false;
    for (size_t position = 0; position < lowerCaseRoot.size(); ++position)
    {
        if (FoldKeyUnit(path[position], true) != lowerCaseRoot[position])
            return false;
    }
    return true;
}

} // namespace

std::string_view TryWriteNormalPathKey(const std::filesystem::path& path, bool foldCase, std::span<char> buffer)
{
    using Unit = std::make_unsigned_t<std::filesystem::path::value_type>;
    constexpr bool kBackslashSeparates = std::filesystem::path::preferred_separator == kWindowsPathSeparator;
    const std::filesystem::path::string_type& native = path.native();
    if (native.empty() || native.size() > buffer.size() || !path.is_absolute())
        return {};
    for (size_t position = 0; position < native.size(); ++position)
    {
        // The bound is checked on the whole unit, before it narrows to one byte.
        const Unit unit = static_cast<Unit>(native[position]);
        if (unit >= kFirstNonAsciiUnit)
            return {};
        const char narrowUnit = static_cast<char>(unit);
        if constexpr (!kBackslashSeparates)
        {
            if (narrowUnit == kWindowsPathSeparator)
                return {};
        }
        buffer[position] = FoldKeyUnit(narrowUnit, foldCase);
    }
    const std::string_view key(buffer.data(), native.size());
    return IsNormalAsciiKey(key) ? key : std::string_view();
}

std::string CaseFoldUtf8(std::string_view utf8)
{
    return Utf8NfcCasefold(utf8);
}

std::string NormalizeForRegistryKey(std::string_view utf8Path)
{
    if (utf8Path.empty())
        return std::string();

    std::string folded = FoldAndNormalizeSeparators(utf8Path);
    if (IsNormalAsciiKey(folded))
        return folded;

    // lexically_normal collapses "." and ".." segments and redundant separators. The path is made from UTF-8 and read
    // back as UTF-8, so the active code page of Windows does not change or refuse a name that is not ASCII.
    return PathToUtf8(PathFromUtf8(folded).lexically_normal());
}

std::string NormalizeForRegistryKey(const std::filesystem::path& path)
{
    if (path.empty())
        return std::string();

#if defined(_WIN32)
    // generic_u8string converts the wide units to UTF-8 with '/' separators. PathToUtf8 would
    // copy the result once more.
    const std::u8string u8 = path.generic_u8string();
    return NormalizeForRegistryKey(std::string_view(reinterpret_cast<const char*>(u8.data()), u8.size()));
#else
    // The units of a path are its UTF-8 bytes, and the key reads them in place.
    return NormalizeForRegistryKey(std::string_view(path.native()));
#endif
}

std::filesystem::path NormalizeForRegistryMap(const std::filesystem::path& path)
{
    if constexpr (kDefaultVolumeLetterCase == PathLetterCase::Kept)
        return path.lexically_normal();
    else
        return PathFromUtf8(NormalizeForRegistryKey(path));
}

std::filesystem::path NormalizePathForMap(const std::filesystem::path& path)
{
    if (path.empty())
        return path;
    if (path.is_absolute())
        return NormalizeForRegistryMap(path);
    std::error_code ec;
    const std::filesystem::path absolute = std::filesystem::absolute(path, ec);
    return NormalizeForRegistryMap(ec ? path : absolute);
}

std::filesystem::path NormalizeMountRoot(const std::filesystem::path& path)
{
    if (path.empty())
        return path;

    std::error_code ec;
    std::filesystem::path p = path.is_absolute() ? path : std::filesystem::absolute(path, ec);
    if (ec)
        p = path;
    p = p.lexically_normal();

    // A trailing separator makes filename() empty and parent_path() name the
    // same directory; strip it so a root spelled "Assets/" keys and joins like
    // "Assets". The loop stops where stepping up no longer changes the path,
    // which is the filesystem root itself.
    std::filesystem::path prev;
    while (!p.empty() && p.filename().empty())
    {
        prev = p;
        p = p.parent_path();
        if (p == prev)
            break;
    }

    return p;
}

std::string CanonicalizeStorePath(std::string s)
{
    for (auto& c : s)
    {
        if (c == kWindowsPathSeparator)
            c = '/';
    }
    while (s.size() >= 2 && s[0] == '.' && s[1] == '/')
        s.erase(0, 2);
    while (!s.empty() && s.back() == '/')
        s.pop_back();
    return s;
}

std::string FoldStorePathKey(std::string_view canonicalStorePath)
{
    if (canonicalStorePath.empty())
        return std::string();
    return FoldAndNormalizeSeparators(canonicalStorePath);
}

// True when the two row paths name one file where names have no letter case. The key also joins "ß" with "ss" and an
// accent with its letter: two files each on Windows, one on macOS.
static bool NamesSameFileWithoutCase(std::string_view left, std::string_view right)
{
#ifdef _WIN32
    const std::optional<std::filesystem::path> leftName = PathFromUtf8IfValid(left);
    const std::optional<std::filesystem::path> rightName = PathFromUtf8IfValid(right);
    return leftName && rightName && Platform::IsSameWindowsName(leftName->native(), rightName->native());
#else
    return FoldStorePathKey(left) == FoldStorePathKey(right);
#endif
}

bool RowKeepsItsPath(std::string_view rowPath, std::string_view pathOnDisk)
{
    if (rowPath == pathOnDisk || kDefaultVolumeLetterCase == PathLetterCase::Kept)
        return rowPath == pathOnDisk;
    return NamesSameFileWithoutCase(rowPath, pathOnDisk) && rowPath != FoldStorePathKey(pathOnDisk);
}

bool TryMakeCanonicalRelativePath(const std::filesystem::path& assetRoot,
                                  const std::filesystem::path& assetPath,
                                  std::string& outCanonical)
{
    outCanonical.clear();
    if (assetRoot.empty() || assetPath.empty())
        return false;

    // An absolute, ASCII, lexically normal root and path need no element walk: their elements are the segments of
    // their keys. The result is the path's own tail after the root, and it is the only memory request.
    std::array<char, kStackPathKeyLength> rootBuffer;
    std::array<char, kStackPathKeyLength> pathBuffer;
    const std::string_view rootKey = TryWriteNormalPathKey(assetRoot, true, rootBuffer);
    const std::string_view pathKey = TryWriteNormalPathKey(assetPath, false, pathBuffer);
    if (!rootKey.empty() && !pathKey.empty())
    {
        if (!IsInsideNormalRoot(rootKey, pathKey))
            return false;
        outCanonical.assign(pathKey.substr(rootKey.size() + 1));
        return true;
    }

    // Skip the fs::absolute syscall when the input is already absolute — source
    // roots always are, and so are the registry-normalized paths on the hot path.
    std::error_code ec;
    const std::filesystem::path absRoot =
        (assetRoot.is_absolute() ? assetRoot : std::filesystem::absolute(assetRoot, ec)).lexically_normal();
    const std::filesystem::path absPath =
        (assetPath.is_absolute() ? assetPath : std::filesystem::absolute(assetPath, ec)).lexically_normal();

    auto elementKey = [](const std::filesystem::path& element) {
        const std::u8string u8 = element.generic_u8string();
        return FoldStorePathKey(std::string_view(reinterpret_cast<const char*>(u8.data()), u8.size()));
    };

    // Containment is decided element by element in the identity domain, so the
    // two sides may arrive in different spellings — a mount root carries the
    // caller's spelling while an asset path has the names of the disk, and
    // fs::path compares case-sensitively.
    // Comparing whole elements is also what keeps ".../Rock" out of ".../Rocks".
    auto rootIt = absRoot.begin();
    auto pathIt = absPath.begin();
    for (; rootIt != absRoot.end(); ++rootIt)
    {
        // A trailing separator yields a final empty element ("a/b/" → a, b, "").
        if (rootIt->empty())
            continue;
        if (pathIt == absPath.end() || elementKey(*rootIt) != elementKey(*pathIt))
            return false;
        ++pathIt;
    }

    // The tail keeps assetPath's OWN spelling. This string is what store rows
    // record and what gets joined back onto a root to reopen the file, and on a
    // case-sensitive filesystem only the on-disk spelling reopens it. Fold it at
    // the point of comparison instead (FoldStorePathKey), never here.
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

std::string_view StorePathParentDir(std::string_view canonicalPath)
{
    const size_t slash = canonicalPath.rfind('/');
    if (slash == std::string_view::npos)
        return {};
    return canonicalPath.substr(0, slash);
}

bool IsAbsoluteStorePath(std::string_view canonicalPath)
{
    if (canonicalPath.empty())
        return false;
    if (canonicalPath.front() == '/')
        return true;
    return StartsWithDrive(canonicalPath) && canonicalPath.substr(kDriveRootLength).starts_with('/');
}

} // namespace GameEngine::AssetPaths
