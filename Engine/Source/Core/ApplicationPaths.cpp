#include "Core/ApplicationPaths.h"
#include "FileSystem/Content/ContentSources.h"
#include "Logger/Logger.h"
#include "Platform/Environment.h"
#include "Types/PathUtils.h"
#if defined(__EMSCRIPTEN__)
#include "Platform/WebPersistentStorage.h"
#endif
#include <algorithm>
#include <cstdlib> // getenv
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <Windows.h> // For GetModuleFileNameW and related Win32 APIs
#include <ShlObj.h>  // SHGetKnownFolderPath
#else
#include <fstream>
#include <limits.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#endif

namespace GameEngine
{

namespace
{
// The first buffer holds the classic Windows path limit; the last holds the longest path Windows opens (32767 units).
constexpr std::size_t kFirstPathUnits = 256;
constexpr std::size_t kLongestPathUnits = 65536;
} // namespace

std::filesystem::path ApplicationPaths::ReadPathIntoGrowingBuffer(
    FunctionRef<std::ptrdiff_t(std::filesystem::path::value_type* buffer, std::size_t size)> read)
{
    std::vector<std::filesystem::path::value_type> buffer;
    for (std::size_t size = kFirstPathUnits; size <= kLongestPathUnits; size *= 2)
    {
        buffer.resize(size);
        const std::ptrdiff_t length = read(buffer.data(), size);
        if (length < 0)
            return {};
        if (static_cast<std::size_t>(length) < size)
            return std::filesystem::path::string_type(buffer.data(), static_cast<std::size_t>(length));
    }
    return {};
}

std::filesystem::path ApplicationPaths::GetExecutableDirectory()
{
    static std::filesystem::path cachedPath;

    // Return cached path if already computed
    if (!cachedPath.empty())
    {
        return cachedPath;
    }

#ifdef _WIN32
    // The call gives the length without the terminator, or the size when it cut the path.
    const std::filesystem::path exePath = ReadPathIntoGrowingBuffer([](wchar_t* buffer, std::size_t size) {
        const DWORD length = GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(size));
        return length == 0 ? std::ptrdiff_t{-1} : static_cast<std::ptrdiff_t>(length);
    });

    if (exePath.empty())
    {
        Logger::Log::Error("Failed to get executable path on Windows");
        cachedPath = std::filesystem::current_path(); // Fallback
        return cachedPath;
    }

    cachedPath = exePath.parent_path();

#elif defined(__APPLE__)
    // The call fails when the buffer is too small; that is a cut path.
    const std::filesystem::path exePath = ReadPathIntoGrowingBuffer([](char* buffer, std::size_t size) {
        uint32_t capacity = static_cast<uint32_t>(size);
        return _NSGetExecutablePath(buffer, &capacity) == 0 ? static_cast<std::ptrdiff_t>(std::strlen(buffer))
                                                             : static_cast<std::ptrdiff_t>(size);
    });

    if (exePath.empty())
    {
        Logger::Log::Error("Failed to get executable path on macOS");
        cachedPath = std::filesystem::current_path(); // Fallback
        return cachedPath;
    }

    // Resolve any symlinks and get the real path
    std::error_code ec;
    auto canonicalPath = std::filesystem::canonical(exePath, ec);
    if (ec)
    {
        Logger::Log::Warning(
            "Failed to canonicalize executable path on macOS: {}", ec.message());
        cachedPath = exePath.parent_path();
    }
    else
    {
        cachedPath = canonicalPath.parent_path();
    }

#elif defined(__EMSCRIPTEN__)
    // There is no executable file on the web. The dist unpacks into the MEMFS
    // root with the same next-to-exe layout desktop staging produces (/Assets,
    // /Packages, /.Cache), so "/" IS the executable directory. Must not
    // fall through to the cwd fallback: EngineCore chdirs to the workspace
    // root during Initialize, which would make this cache the project dir.
    cachedPath = "/";

#else
    // Linux (and other Unix-like systems with /proc/self/exe)
    // readlink fills the whole buffer when it cut the path.
    const std::filesystem::path exePath = ReadPathIntoGrowingBuffer([](char* buffer, std::size_t size) {
        return static_cast<std::ptrdiff_t>(readlink("/proc/self/exe", buffer, size));
    });

    if (exePath.empty())
    {
        Logger::Log::Error("Failed to get executable path on Unix");
        cachedPath = std::filesystem::current_path(); // Fallback
        return cachedPath;
    }

    cachedPath = exePath.parent_path();
#endif

    Logger::Log::Debug("Executable directory: {}", PathToUtf8(cachedPath));
    return cachedPath;
}

std::filesystem::path ApplicationPaths::GetBundleResourcesDirectory(const std::filesystem::path& executableDirectory)
{
#if defined(__APPLE__)
    const std::filesystem::path exeDir = NormalizeDirectory(executableDirectory);
    if (exeDir.filename() != "MacOS")
        return {};
    const std::filesystem::path contentsDir = exeDir.parent_path();
    if (contentsDir.filename() != "Contents")
        return {};
    return contentsDir / "Resources";
#else
    (void)executableDirectory;
    return {};
#endif
}

std::filesystem::path ApplicationPaths::GetInstallAssetsRoot()
{
    // The executable does not move while it runs, so the layout rule is evaluated once; every
    // later call is a copy of the answer.
    static const std::filesystem::path installAssetsRoot = InstallAssetsRootFor(GetExecutableDirectory());
    return installAssetsRoot;
}

std::filesystem::path ApplicationPaths::FindInstalledShaderFolder(const std::filesystem::path& folder,
                                                                  const std::filesystem::path& file)
{
    std::filesystem::path shaderFolder = GetInstallAssetsRoot() / "Shaders" / folder;
    if (!FileSystem::ContentOrDiskHasFile(shaderFolder / file))
        return {};
    return shaderFolder;
}

std::filesystem::path ApplicationPaths::InstallAssetsRootFor(const std::filesystem::path& executableDirectory)
{
    const std::filesystem::path contentRoot = InstallContentRootFor(executableDirectory);
    return contentRoot.empty() ? contentRoot : contentRoot / "Assets";
}

std::filesystem::path ApplicationPaths::InstallContentRootFor(const std::filesystem::path& executableDirectory)
{
    const std::filesystem::path exeDir = NormalizeDirectory(executableDirectory);
    if (exeDir.empty())
    {
        return {};
    }

    // A bundle's content root is Contents/Resources; any other executable's is its own directory.
    // GetBundleResourcesDirectory() reads only the path, so a Resources folder that another target
    // staged beside a flat tree (bin/<Config>/Tests) never becomes the content root.
    const std::filesystem::path bundleResources = GetBundleResourcesDirectory(exeDir);
    return bundleResources.empty() ? exeDir : bundleResources;
}

std::filesystem::path ApplicationPaths::GetScriptsAssemblyDirectory()
{
    // Scripts assembly OUTPUT directory: <exe>/ScriptAssemblies
    auto exeDir = GetExecutableDirectory();
    auto outDir = exeDir / "ScriptAssemblies";

    // Ensure the directory exists (best-effort)
    std::error_code ec;
    std::filesystem::create_directories(outDir, ec);
    if (ec)
    {
        Logger::Log::Warning("Failed to create scripts assembly output directory: {} - {}", PathToUtf8(outDir), ec.message());
    }

    return outDir;
}

void ApplicationPaths::EnsureWorkingDirectoryMatchesExecutable()
{
    EnsureWorkingDirectoryMatches(GetExecutableDirectory());
}

void ApplicationPaths::EnsureWorkingDirectoryMatches(const std::filesystem::path& directory)
{
    namespace fs = std::filesystem;

    if (directory.empty())
    {
        return;
    }

    std::error_code ec;

    fs::path target = directory;
    if (!target.is_absolute())
    {
        fs::path abs = fs::absolute(target, ec);
        if (!ec)
        {
            target = abs;
        }
        ec.clear();
    }

    target = target.lexically_normal();

    fs::path current = fs::current_path(ec);
    if (ec)
    {
        ec.clear();
        current.clear();
    }

    if (!current.empty() && current == target)
    {
        Logger::Log::Debug("Working directory already matches requested location");
        return;
    }

    Logger::Log::Info("Working directory mismatch detected:");
    if (!current.empty())
    {
        Logger::Log::Info("  Current: {}", PathToUtf8(current));
    }
    Logger::Log::Info("  Desired: {}", PathToUtf8(target));
    Logger::Log::Info("Setting working directory to match desired location...");

    fs::current_path(target, ec);
    if (ec)
    {
        Logger::Log::Error("Failed to set working directory: {}", ec.message());
    }
    else
    {
        Logger::Log::Info("Working directory updated to: {}", PathToUtf8(target));
    }
}

static std::filesystem::path NormalizeUserDir(std::filesystem::path p)
{
    namespace fs = std::filesystem;
    if (p.empty())
        return p;

    std::error_code ec;
    if (!p.is_absolute())
    {
        p = fs::absolute(p, ec);
        ec.clear();
    }

    // Avoid canonical() here to prevent IO and failures on non-existent paths; callers can create dirs.
    return p.lexically_normal();
}

#if defined(__EMSCRIPTEN__)
// User data and caches live under the persistent (OPFS) projects mount —
// $HOME here is emscripten's MEMFS /home/web_user, which dies with the tab,
// and a second OPFS mount would alias the projects tree (see
// Platform/WebPersistentStorage.h). Creation is gated on the mount existing:
// create_directories called before WebMain mounts OPFS would plant a MEMFS
// directory at the mount point and poison the mount itself.
static std::filesystem::path WebPersistentDir(const char* root)
{
    std::filesystem::path p(root);
    std::error_code ec;
    if (std::filesystem::is_directory(p.parent_path(), ec))
        std::filesystem::create_directories(p, ec);
    return p;
}
#endif

std::filesystem::path ApplicationPaths::GetUserCacheDirectory()
{
    namespace fs = std::filesystem;
    std::error_code ec;

#if defined(__EMSCRIPTEN__)
    return WebPersistentDir(Platform::Web::kUserCacheDir);
#elif defined(_WIN32)
    // Prefer LocalAppData for caches (non-roaming). Fall back to AppData if needed.
    if (const std::optional<fs::path> p = Platform::EnvironmentPath("LOCALAPPDATA"))
        return NormalizeUserDir(*p);
    if (const std::optional<fs::path> p = Platform::EnvironmentPath("APPDATA"))
        return NormalizeUserDir(*p);
    return NormalizeUserDir(fs::temp_directory_path(ec));
#elif defined(__APPLE__)
    if (const char* home = std::getenv("HOME"); home && *home)
        return NormalizeUserDir(fs::path(home) / "Library" / "Caches");
    return NormalizeUserDir(fs::temp_directory_path(ec));
#else
    if (const char* p = std::getenv("XDG_CACHE_HOME"); p && *p)
        return NormalizeUserDir(fs::path(p));
    if (const char* home = std::getenv("HOME"); home && *home)
        return NormalizeUserDir(fs::path(home) / ".cache");
    return NormalizeUserDir(fs::temp_directory_path(ec));
#endif
}

std::filesystem::path ApplicationPaths::GetUserDataDirectory()
{
    namespace fs = std::filesystem;
    std::error_code ec;

#if defined(__EMSCRIPTEN__)
    return WebPersistentDir(Platform::Web::kUserDataDir);
#elif defined(_WIN32)
    // Prefer roaming AppData for user data/settings. Fall back to LocalAppData.
    if (const std::optional<fs::path> p = Platform::EnvironmentPath("APPDATA"))
        return NormalizeUserDir(*p);
    if (const std::optional<fs::path> p = Platform::EnvironmentPath("LOCALAPPDATA"))
        return NormalizeUserDir(*p);
    return NormalizeUserDir(fs::temp_directory_path(ec));
#elif defined(__APPLE__)
    if (const char* home = std::getenv("HOME"); home && *home)
        return NormalizeUserDir(fs::path(home) / "Library" / "Application Support");
    return NormalizeUserDir(fs::temp_directory_path(ec));
#else
    if (const char* p = std::getenv("XDG_DATA_HOME"); p && *p)
        return NormalizeUserDir(fs::path(p));
    if (const char* home = std::getenv("HOME"); home && *home)
        return NormalizeUserDir(fs::path(home) / ".local" / "share");
    return NormalizeUserDir(fs::temp_directory_path(ec));
#endif
}

std::filesystem::path ApplicationPaths::GetUserDocumentsDirectory()
{
    namespace fs = std::filesystem;
    std::error_code ec;

#if defined(_WIN32)
    // Prefer the Known Folder API (more correct than env vars).
    PWSTR widePath = nullptr;
    const HRESULT hr = SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &widePath);
    if (SUCCEEDED(hr) && widePath && widePath[0] != L'\0')
    {
        fs::path p(widePath);
        CoTaskMemFree(widePath);
        return NormalizeUserDir(p);
    }
    if (widePath)
    {
        CoTaskMemFree(widePath);
    }

    // Fallback: %USERPROFILE%\\Documents
    if (const std::optional<fs::path> profile = Platform::EnvironmentPath("USERPROFILE"))
    {
        return NormalizeUserDir(*profile / "Documents");
    }
    return NormalizeUserDir(fs::temp_directory_path(ec));
#elif defined(__APPLE__)
    if (const char* home = std::getenv("HOME"); home && *home)
        return NormalizeUserDir(fs::path(home) / "Documents");
    return NormalizeUserDir(fs::temp_directory_path(ec));
#else
    auto Trim = [](std::string& s)
    {
        while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t'))
            s.pop_back();
        size_t i = 0;
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t'))
            ++i;
        if (i > 0)
            s.erase(0, i);
    };

    // Best-effort parse of XDG user-dirs config (user-dirs.dirs) for XDG_DOCUMENTS_DIR.
    // Example line: XDG_DOCUMENTS_DIR="$HOME/Documents"
    auto TryParseXdgDocumentsDir = [&]() -> fs::path
    {
        const char* home = std::getenv("HOME");
        if (!home || !*home)
            return {};

        fs::path configHome;
        if (const char* xdgCfg = std::getenv("XDG_CONFIG_HOME"); xdgCfg && *xdgCfg)
            configHome = fs::path(xdgCfg);
        else
            configHome = fs::path(home) / ".config";

        const fs::path userDirs = (configHome / "user-dirs.dirs").lexically_normal();
        std::ifstream in(userDirs);
        if (!in.is_open())
            return {};

        std::string line;
        while (std::getline(in, line))
        {
            Trim(line);
            if (line.empty() || line[0] == '#')
                continue;

            constexpr const char* kKey = "XDG_DOCUMENTS_DIR=";
            if (line.rfind(kKey, 0) != 0)
                continue;

            std::string rhs = line.substr(std::char_traits<char>::length(kKey));
            Trim(rhs);

            // Expect quoted value.
            if (rhs.size() >= 2 && (rhs.front() == '"' || rhs.front() == '\'') && rhs.back() == rhs.front())
            {
                rhs = rhs.substr(1, rhs.size() - 2);
            }

            // Replace $HOME prefix when present.
            constexpr const char* kHomeVar = "$HOME";
            if (rhs.rfind(kHomeVar, 0) == 0)
            {
                rhs = std::string(home) + rhs.substr(std::char_traits<char>::length(kHomeVar));
            }

            if (rhs.empty())
                return {};

            fs::path p(rhs);
            return NormalizeUserDir(p);
        }
        return {};
    };

    if (fs::path p = TryParseXdgDocumentsDir(); !p.empty())
        return p;

    // Fallback: ~/Documents
    if (const char* home = std::getenv("HOME"); home && *home)
        return NormalizeUserDir(fs::path(home) / "Documents");
    return NormalizeUserDir(fs::temp_directory_path(ec));
#endif
}

std::string ApplicationPaths::ReplaceRefusedNameCharacters(std::string_view name)
{
    auto isBad = [](unsigned char c) -> bool
    {
        // Windows-forbidden or generally problematic: <>:"/\\|?* and control chars.
        if (c < 32)
            return true;
        switch (c)
        {
            case '<':
            case '>':
            case ':':
            case '"':
            case '/':
            case '\\':
            case '|':
            case '?':
            case '*': return true;
            default: return false;
        }
    };

    std::string out;
    out.reserve(name.size());
    for (char ch : name)
    {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (isBad(c))
        {
            out.push_back('_');
            continue;
        }
        out.push_back(ch);
    }
    return out;
}

std::string ApplicationPaths::SanitizeForFolderName(std::string_view name)
{
    std::string out = ReplaceRefusedNameCharacters(name);

    // Trim leading/trailing spaces.
    size_t start = 0;
    while (start < out.size() && out[start] == ' ')
        ++start;
    size_t end = out.size();
    while (end > start && out[end - 1] == ' ')
        --end;
    if (start != 0 || end != out.size())
        out = out.substr(start, end - start);

    // Windows renames a name that ends in '.' or ' '. Strip them on every host, so that a name made on macOS
    // for Windows is the same name.
    while (!out.empty() && (out.back() == ' ' || out.back() == '.'))
        out.pop_back();

    if (out.empty())
        out = "App";
    // A device name gets '_' before its first dot, or at its end: "Aux" gives "Aux_", "con.game" gives "con_.game".
    if (IsWindowsSpecialPathPart(out))
        out.insert(std::min(out.find('.'), out.size()), 1, '_');
    return out;
}

std::filesystem::path ApplicationPaths::GetBundledShaderCacheRoot()
{
#if defined(__EMSCRIPTEN__)
    // The cook ships in the wasm preload at the MEMFS root.
    const std::filesystem::path bundleCache{"/.Cache/Shaders"};
#else
    // A desktop export stages the cook in the content root: Contents/Resources in a macOS bundle,
    // the executable's directory otherwise.
    const std::filesystem::path contentRoot = InstallContentRootFor(GetExecutableDirectory());
    if (contentRoot.empty())
        return {};
    const std::filesystem::path bundleCache = contentRoot / ".Cache" / "Shaders";
#endif
    std::error_code ec;
    return std::filesystem::is_directory(bundleCache, ec) ? bundleCache : std::filesystem::path{};
}

std::filesystem::path ApplicationPaths::FindFileUpward(std::filesystem::path start, const std::filesystem::path& relative)
{
    std::error_code ec;
    while (!start.empty())
    {
        const std::filesystem::path candidate = start / relative;
        if (std::filesystem::is_regular_file(candidate, ec))
            return candidate;
        const std::filesystem::path parent = start.parent_path();
        if (parent == start)
            break;
        start = parent;
    }
    return {};
}

} // namespace GameEngine
