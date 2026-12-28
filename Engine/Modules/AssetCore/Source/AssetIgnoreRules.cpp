#include "AssetCore/AssetIgnoreRules.h"
#include "AssetCore/PathNormalization.h"
#include "FileSystem/SharedFileRead.h"
#include "Logger/Logger.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>

namespace GameEngine
{
namespace
{

// Unicode case fold and NFC, the same form as the registry's path keys, so a rule and a path
// compare equal in any case.
static std::string CaseFoldForMatch(std::string_view s)
{
    return AssetPaths::CaseFoldUtf8(s);
}

static std::string NormalizeCanonicalPath(std::string_view in)
{
    // Normalize to forward slashes, remove leading "./", collapse duplicate slashes, trim trailing slashes.
    std::string s;
    s.reserve(in.size());
    for (char c : in)
    {
        if (c == '\\')
            s.push_back('/');
        else
            s.push_back(c);
    }

    // Strip leading "./"
    while (s.size() >= 2 && s[0] == '.' && s[1] == '/')
    {
        s.erase(s.begin(), s.begin() + 2);
    }

    // Strip leading '/'
    while (!s.empty() && s.front() == '/')
    {
        s.erase(s.begin());
    }

    // Collapse '//' (simple pass)
    for (;;)
    {
        auto pos = s.find("//");
        if (pos == std::string::npos)
            break;
        s.erase(pos, 1);
    }

    // Remove trailing slashes
    while (!s.empty() && s.back() == '/')
    {
        s.pop_back();
    }

    return s;
}

static std::string NormalizeIgnoreRule(std::string_view in)
{
    // Similar to NormalizeCanonicalPath, but preserves a trailing '/' so rules like "DirName/" keep meaning.
    std::string s;
    s.reserve(in.size());
    for (char c : in)
    {
        if (c == '\\')
            s.push_back('/');
        else
            s.push_back(c);
    }

    // Strip leading "./"
    while (s.size() >= 2 && s[0] == '.' && s[1] == '/')
    {
        s.erase(s.begin(), s.begin() + 2);
    }

    // Strip leading '/'
    while (!s.empty() && s.front() == '/')
    {
        s.erase(s.begin());
    }

    // Collapse '//' (simple pass)
    for (;;)
    {
        auto pos = s.find("//");
        if (pos == std::string::npos)
            break;
        s.erase(pos, 1);
    }

    return s;
}

// A path spelled under the root (every directory-walk entry) is relative by its
// spelling alone. Only a different spelling of the root (drive case, a link) needs
// the file system: std::filesystem::relative canonicalizes both paths on every call.
static std::string TryGetCanonicalRelativeNoThrow(const std::filesystem::path& assetRoot,
                                                  const std::filesystem::path& absOrRel)
{
    const std::filesystem::path abs =
        (absOrRel.is_relative() ? assetRoot / absOrRel : absOrRel).lexically_normal();
    const std::filesystem::path lexical = RelativePathUnderRoot(abs, assetRoot);
    if (!lexical.empty())
    {
        return NormalizeCanonicalPath(PathToUtf8(lexical));
    }

    std::error_code ec;
    std::filesystem::path relativePath = std::filesystem::relative(abs, assetRoot, ec);
    if (ec)
    {
        // Fallback to best-effort normalized string; this is primarily for logging/debugging
        // and should not crash.
        return NormalizeCanonicalPath(PathToUtf8(abs));
    }

    return NormalizeCanonicalPath(PathToUtf8(relativePath));
}

// One directory-segment test for every reader, so a name rule and a name-prefix rule mean the
// same thing wherever a segment is read. Returns the name or the name prefix that matched, or
// null. `foldedSegment` has already been through CaseFoldForMatch.
static const std::string* FindIgnoredDirectorySegmentRule(const AssetIgnoreRules& rules,
                                                          const std::string& foldedSegment)
{
    const auto name = rules.ignoredDirNamesLower.find(foldedSegment);
    if (name != rules.ignoredDirNamesLower.end())
        return &*name;

    for (const std::string& namePrefix : rules.ignoredDirNamePrefixesLower)
    {
        if (foldedSegment.starts_with(namePrefix))
            return &namePrefix;
    }

    return nullptr;
}

// The marker file that `directory` holds when it has a tool output name, or null. Reads the
// disk only for a folder with one of the names. `foldedName` has been through CaseFoldForMatch.
static const std::string* FindToolOutputMarker(const AssetIgnoreRules& rules, const std::string& foldedName,
                                               const std::filesystem::path& directory)
{
    if (!rules.toolOutputDirNamesLower.Contains(foldedName))
        return nullptr;
    for (const std::string& marker : rules.toolOutputMarkerFileNames)
    {
        std::error_code ec;
        if (std::filesystem::is_regular_file(directory / marker, ec))
            return &marker;
    }
    return nullptr;
}

constexpr std::string_view kUtf8ByteOrderMark = "\xEF\xBB\xBF";
constexpr std::string_view kUtf16LittleEndianMark = "\xFF\xFE";
constexpr std::string_view kUtf16BigEndianMark = "\xFE\xFF";

void WarnLineIsNoRule(const std::filesystem::path& ignoreFile, size_t lineNumber, std::string_view lineText)
{
    Logger::Log::Warning("AssetIgnoreRules: '{}' line {}: '{}' names no folder, file or extension; the line is skipped.",
                         PathToUtf8(ignoreFile), lineNumber, lineText);
}

void WarnLineIsNotUtf8(const std::filesystem::path& ignoreFile, size_t lineNumber)
{
    Logger::Log::Warning("AssetIgnoreRules: '{}' line {}: the text is not UTF-8; the line is skipped. Save the file as UTF-8.",
                         PathToUtf8(ignoreFile), lineNumber);
}

// The zero byte that Signature folds after each rule, so "ab" + "c" hashes apart from "a" + "bc".
constexpr std::string_view kSignatureRuleEnd{"\0", 1};

// Folds each rule of `rules` into `hash` in sorted order: the kind byte, the rule, the end byte.
template <typename RuleSet>
uint64_t FoldSortedRules(uint64_t hash, char kind, const RuleSet& rules)
{
    std::vector<std::string_view> sorted(rules.begin(), rules.end());
    std::sort(sorted.begin(), sorted.end());
    for (const std::string_view rule : sorted)
    {
        hash = Hashing::Fnv1a64(std::string_view(&kind, 1), hash);
        hash = Hashing::Fnv1a64(rule, hash);
        hash = Hashing::Fnv1a64(kSignatureRuleEnd, hash);
    }
    return hash;
}

// Folds the kind byte once, then each rule of `rules` in its own order with the end byte.
uint64_t FoldOrderedRules(uint64_t hash, char kind, const std::vector<std::string>& rules)
{
    hash = Hashing::Fnv1a64(std::string_view(&kind, 1), hash);
    for (const std::string& rule : rules)
    {
        hash = Hashing::Fnv1a64(rule, hash);
        hash = Hashing::Fnv1a64(kSignatureRuleEnd, hash);
    }
    return hash;
}

} // namespace

AssetIgnoreRules AssetIgnoreRules::CreateDefault()
{
    AssetIgnoreRules r;

    // Directories
    const char* dirs[] = {
        ".git",
        ".cache",   // some tools use lowercase
        ".cache/",  // defensive
        ".cache\\", // defensive
        ".cache ",
        ".cache.",
        ".cache_",
        ".cache-",
        ".cache+",
        ".cache~",
        ".Cache",
        ".MyEngine",
        ".Editor",
        "CMakeFiles", // a CMake build tree's own sources (CMakeCXXCompilerId.cpp defines main)
        ".vcpkg",
        "node_modules",
        "__pycache__",
        "site-packages",
        ".venv",
        "venv",
        "__MACOSX"};

    for (const char* d : dirs)
    {
        std::string s = d;
        // Strip accidental trailing slashes/backslashes/spaces from the static list.
        while (!s.empty() && (s.back() == '/' || s.back() == '\\' || s.back() == ' '))
            s.pop_back();
        if (!s.empty())
            r.ignoredDirNamesLower.insert(CaseFoldForMatch(s));
    }

    // Directory-name prefixes. CLion writes one build tree per configuration
    // beside the sources it builds ("cmake-build-debug", "cmake-build-release").
    r.ignoredDirNamePrefixesLower.push_back(CaseFoldForMatch("cmake-build-"));

    // Tool output folders. A game also uses these names for content ("Generated" world
    // data, a "Library" scene), so only the root's own folders and marked folders are ignored.
    const char* toolOutputDirs[] = {"Generated", "Library", "build", "out", "bin", "obj"};
    for (const char* toolOutputDir : toolOutputDirs)
    {
        std::string name = CaseFoldForMatch(toolOutputDir);
        r.toolOutputDirNamesLower.Insert(name);
        name.push_back('/');
        r.ignoredPrefixesLower.push_back(std::move(name));
    }
    std::sort(r.ignoredPrefixesLower.begin(), r.ignoredPrefixesLower.end());
    r.toolOutputMarkerFileNames = {"CMakeCache.txt", "pyvenv.cfg"};

    // Files
    const char* files[] = {
        "AssetDatabase.assetdb", // authoritative DB
        ".assetmanifest",        // published stored-identity manifest (lives inside Assets/)
        ".assetignore",          // per-project ignore file
        "CMakeLists.txt",        // build definition, not content
        ".ds_store",
        "thumbs.db",
        "desktop.ini",
        "pyvenv.cfg"};

    for (const char* f : files)
    {
        r.ignoredFileNamesLower.insert(CaseFoldForMatch(f));
    }

    // Extensions. Build/tooling project files are never assets: a
    // user-authored .csproj inside the asset root belongs to the scripting
    // system, which watches it through its own FileWatcher, not the asset
    // registry.
    const char* exts[] = {
        ".meta",
        ".tmp",
        ".pyc",
        ".pyo",
        ".pyd",
        ".csproj",
        ".sln",
        ".slnx",
        ".vcxproj"};

    for (const char* e : exts)
    {
        std::string ext = CaseFoldForMatch(e);
        if (!ext.empty() && ext[0] != '.')
            ext.insert(ext.begin(), '.');
        r.ignoredExtensionsLower.insert(ext);
    }

    return r;
}

AssetIgnoreRules AssetIgnoreRules::LoadForAssetRoot(const std::filesystem::path& assetRoot)
{
    // A broken ignore file must not stop a project from opening: it is reported and skipped.
    AssetIgnoreRules rules;
    const AssetIgnoreFileState state = LoadIgnoreFile(assetRoot, rules);
    if (state == AssetIgnoreFileState::Unreadable || state == AssetIgnoreFileState::Utf16)
        WarnIgnoreFileNotRead(assetRoot, state, "only the built-in ignore rules apply");
    return rules;
}

void AssetIgnoreRules::WarnIgnoreFileNotRead(const std::filesystem::path& assetRoot, AssetIgnoreFileState state,
                                             std::string_view whatApplies)
{
    const std::string ignoreFile = PathToUtf8(assetRoot / ".assetignore");
    if (state == AssetIgnoreFileState::Utf16)
    {
        Logger::Log::Warning("AssetIgnoreRules: '{}' is UTF-16 text; {}. Save the file as UTF-8.", ignoreFile,
                             whatApplies);
        return;
    }
    Logger::Log::Warning("AssetIgnoreRules: cannot read '{}'; {}. Check that the file is a readable UTF-8 text file "
                         "and that no other program holds it open.",
                         ignoreFile, whatApplies);
}

AssetIgnoreFileState AssetIgnoreRules::LoadIgnoreFile(const std::filesystem::path& assetRoot, AssetIgnoreRules& r)
{
    r = CreateDefault();

    const std::filesystem::path ignoreFile = assetRoot / ".assetignore";
    std::error_code ec;
    const bool present = std::filesystem::exists(ignoreFile, ec);
    if (!present && !ec)
        return AssetIgnoreFileState::Missing;

    String text;
    if (ec || !ReadFileTextShared(ignoreFile, text))
        return AssetIgnoreFileState::Unreadable;

    std::string_view body = text;
    if (body.starts_with(kUtf16LittleEndianMark) || body.starts_with(kUtf16BigEndianMark))
        return AssetIgnoreFileState::Utf16;
    if (body.starts_with(kUtf8ByteOrderMark))
        body.remove_prefix(kUtf8ByteOrderMark.size());

    size_t lineNumber = 0;
    for (const std::string_view field : Split(body, '\n'))
    {
        ++lineNumber;
        // The trim also removes the CR of a CRLF line end.
        const std::string_view lineText = TrimWhitespaceView(field);
        if (lineText.empty() || lineText.front() == '#')
            continue;
        // A path never holds a NUL byte. It marks UTF-16 text with no byte order mark.
        if (!IsValidUtf8(lineText) || lineText.find('\0') != std::string_view::npos)
        {
            WarnLineIsNotUtf8(ignoreFile, lineNumber);
            continue;
        }

        // Normalize slashes and leading '/' but preserve trailing '/' markers.
        std::string rule = NormalizeIgnoreRule(lineText);
        if (rule.empty())
        {
            WarnLineIsNoRule(ignoreFile, lineNumber, lineText);
            continue;
        }

        // Prefix ignore: "prefix/**"
        if (rule.size() >= 3 && rule.ends_with("/**"))
        {
            std::string prefix = rule.substr(0, rule.size() - 3);
            prefix = NormalizeCanonicalPath(prefix);
            if (!prefix.empty())
            {
                prefix = CaseFoldForMatch(prefix);
                if (!prefix.ends_with('/'))
                    prefix.push_back('/');
                r.ignoredPrefixesLower.push_back(std::move(prefix));
            }
            else
            {
                WarnLineIsNoRule(ignoreFile, lineNumber, lineText);
            }
            continue;
        }

        // Directory rule: "DirName/" OR "Some/Prefix/"
        if (rule.ends_with('/'))
        {
            rule.pop_back();
            rule = NormalizeCanonicalPath(rule);
            if (rule.empty())
            {
                WarnLineIsNoRule(ignoreFile, lineNumber, lineText);
                continue;
            }

            if (rule.find('/') == std::string::npos)
            {
                r.ignoredDirNamesLower.insert(CaseFoldForMatch(rule));
            }
            else
            {
                std::string prefix = CaseFoldForMatch(rule);
                if (!prefix.ends_with('/'))
                    prefix.push_back('/');
                r.ignoredPrefixesLower.push_back(std::move(prefix));
            }
            continue;
        }

        // Extension ignore: "*.ext" or ".ext"
        if (rule.starts_with("*.") || rule.starts_with('.'))
        {
            std::string ext = rule.starts_with("*.") ? rule.substr(1) : rule;
            ext = CaseFoldForMatch(ext);
            if (!ext.empty() && ext[0] != '.')
                ext.insert(ext.begin(), '.');
            r.ignoredExtensionsLower.insert(std::move(ext));
            continue;
        }

        // Fallback: treat as prefix (exact directory/file prefix)
        {
            std::string prefix = CaseFoldForMatch(rule);
            if (!prefix.ends_with('/'))
                prefix.push_back('/');
            r.ignoredPrefixesLower.push_back(std::move(prefix));
        }
    }

    // Keep prefixes deterministic and efficient to scan.
    std::sort(r.ignoredPrefixesLower.begin(), r.ignoredPrefixesLower.end());
    r.ignoredPrefixesLower.erase(
        std::unique(r.ignoredPrefixesLower.begin(), r.ignoredPrefixesLower.end()),
        r.ignoredPrefixesLower.end());

    return AssetIgnoreFileState::Loaded;
}

std::string AssetIgnoreRules::PackageTestsFolder(const std::filesystem::path& sourceRoot,
                                                 const std::filesystem::path& packageRoot)
{
    if (packageRoot.empty())
        return {};
    const std::filesystem::path testsFolder = (packageRoot / "Tests").lexically_normal();
    const std::filesystem::path relative = testsFolder.lexically_relative(sourceRoot.lexically_normal());
    if (relative.empty() || *relative.begin() == "..")
        return {};
    return CaseFoldForMatch(NormalizeCanonicalPath(PathToUtf8(relative)));
}

void AssetIgnoreRules::IgnorePackageTestsFolder(const std::filesystem::path& sourceRoot,
                                                const std::filesystem::path& packageRoot)
{
    std::string prefix = PackageTestsFolder(sourceRoot, packageRoot);
    if (prefix.empty())
        return;
    prefix.push_back('/');
    ignoredPrefixesLower.push_back(std::move(prefix));
    std::sort(ignoredPrefixesLower.begin(), ignoredPrefixesLower.end());
    ignoredPrefixesLower.erase(std::unique(ignoredPrefixesLower.begin(), ignoredPrefixesLower.end()),
                               ignoredPrefixesLower.end());
}

bool AssetIgnoreRules::ShouldIgnoreCanonicalRelativePath(std::string_view canonicalRel) const
{
    if (canonicalRel.empty())
        return true;

    const std::string norm = CaseFoldForMatch(NormalizeCanonicalPath(canonicalRel));
    if (norm.empty())
        return true;

    const std::filesystem::path p = PathFromUtf8(norm);
    const std::string filename = CaseFoldForMatch(PathToUtf8(p.filename()));

    if (!filename.empty() && filename[0] == '.')
        return true;

    if (ignoredFileNamesLower.find(filename) != ignoredFileNamesLower.end())
        return true;

    const std::string ext = CaseFoldForMatch(PathToUtf8(p.extension()));
    if (!ext.empty())
    {
        if (ignoredExtensionsLower.find(ext) != ignoredExtensionsLower.end())
            return true;
    }

    // Directory segment ignore
    for (const auto& seg : p.parent_path())
    {
        const std::string s = CaseFoldForMatch(PathToUtf8(seg));
        if (!s.empty() && FindIgnoredDirectorySegmentRule(*this, s))
            return true;
    }

    // Prefix ignore
    for (const auto& pref : ignoredPrefixesLower)
    {
        if (!pref.empty() && norm.starts_with(pref))
            return true;
    }

    return false;
}

bool AssetIgnoreRules::ShouldIgnoreDirectory(const std::filesystem::path& directoryPath,
                                            const std::filesystem::path& assetRoot) const
{
    // Quick check by directory name.
    const std::string nameLower = CaseFoldForMatch(PathToUtf8(directoryPath.filename()));
    if (!nameLower.empty() && nameLower[0] == '.')
        return true;
    if (!nameLower.empty() && FindIgnoredDirectorySegmentRule(*this, nameLower))
        return true;
    const std::filesystem::path directoryOnDisk =
        directoryPath.is_absolute() ? directoryPath : assetRoot / directoryPath;
    if (!nameLower.empty() && FindToolOutputMarker(*this, nameLower, directoryOnDisk))
        return true;

    // Prefix ignore (root-relative)
    const std::string relLower = CaseFoldForMatch(TryGetCanonicalRelativeNoThrow(assetRoot, directoryPath));
    if (!relLower.empty())
    {
        std::string relWithSlash = relLower;
        if (!relWithSlash.ends_with('/'))
            relWithSlash.push_back('/');

        for (const auto& pref : ignoredPrefixesLower)
        {
            if (!pref.empty() && relWithSlash.starts_with(pref))
                return true;
        }
    }

    return false;
}

bool AssetIgnoreRules::ShouldIgnoreFile(const std::filesystem::path& filePath,
                                       const std::filesystem::path& assetRoot) const
{
    const std::string rel = TryGetCanonicalRelativeNoThrow(assetRoot, filePath);
    return ShouldIgnoreCanonicalRelativePath(rel);
}

std::optional<AssetIgnoreRules::IgnoredFolder> AssetIgnoreRules::FindIgnoredFolder(
    std::string_view canonicalRel, const std::filesystem::path& assetRoot) const
{
    const std::string relativePath = NormalizeCanonicalPath(canonicalRel);
    for (size_t slash = relativePath.find('/'); slash != std::string::npos; slash = relativePath.find('/', slash + 1))
    {
        const std::string folder = relativePath.substr(0, slash);
        const size_t nameStart = folder.find_last_of('/') + 1;
        const std::string name = folder.substr(nameStart);
        if (name.empty() || name[0] == '.')
            return std::nullopt;

        const std::string foldedName = CaseFoldForMatch(name);
        const std::filesystem::path folderOnDisk = assetRoot / folder;
        if (const std::string* rule = FindIgnoredDirectorySegmentRule(*this, foldedName))
        {
            if (*rule == foldedName)
                return IgnoredFolder{folderOnDisk, "the asset ignore rules skip every folder named '" + name + "'"};
            return IgnoredFolder{folderOnDisk,
                                 "the asset ignore rules skip every folder whose name starts with '" + *rule + "'"};
        }
        const std::string foldedFolder = CaseFoldForMatch(folder) + '/';
        for (const std::string& prefix : ignoredPrefixesLower)
        {
            if (foldedFolder.starts_with(prefix))
                return IgnoredFolder{folderOnDisk, "the asset ignore rules skip '" + folder + "' under the asset root"};
        }
        if (const std::string* marker = FindToolOutputMarker(*this, foldedName, folderOnDisk))
            return IgnoredFolder{folderOnDisk, "the folder holds " + *marker + ", so it is tool output"};
    }
    return std::nullopt;
}

uint64_t AssetIgnoreRules::Signature() const
{
    // FNV-1a 64 over a deterministic, sorted, type-prefixed serialization
    // of every rule. Type prefix prevents a rule that happens to match
    // across categories (e.g. an extension "*.txt" colliding with a prefix
    // "*.txt/") from producing identical signatures.
    uint64_t hash = Hashing::kFnv1a64OffsetBasis;
    hash = FoldSortedRules(hash, 'D', ignoredDirNamesLower);
    hash = FoldSortedRules(hash, 'F', ignoredFileNamesLower);
    hash = FoldSortedRules(hash, 'E', ignoredExtensionsLower);
    hash = FoldSortedRules(hash, 'T', toolOutputDirNamesLower);
    hash = FoldSortedRules(hash, 'M', toolOutputMarkerFileNames);

    // ignoredPrefixesLower is already a vector; preserve its existing order
    // so the signature is stable across sessions that read the same .assetignore
    // (rule order matters for prefix shadowing).
    hash = FoldOrderedRules(hash, 'P', ignoredPrefixesLower);

    // Directory-name prefixes, same treatment: a vector whose order is its own.
    hash = FoldOrderedRules(hash, 'N', ignoredDirNamePrefixesLower);

    // Reserve 0 as "no signature recorded".
    return hash == 0 ? 1 : hash;
}

} // namespace GameEngine

