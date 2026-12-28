#include "NativeScripting/BuildCacheRecord.h"

#include "Types/PathUtils.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <fstream>
#include <system_error>

namespace GameEngine
{
namespace NativeScripting
{
namespace
{

// The cache roots of `root`, in probe order: a project root keeps its caches in its .Cache
// folder; a package module's CacheDir keeps them directly.
std::array<std::filesystem::path, 2> CacheRootsOf(const std::filesystem::path& root)
{
    return {root / ".Cache", root};
}

// The folder under a cache root that holds one cache for each configuration.
constexpr const char* kNativeModuleCacheFolderName = "NativeScripts";

} // namespace

std::filesystem::path NativeModuleCacheDir(const std::filesystem::path& cacheRoot, std::string_view configuration)
{
    return cacheRoot / kNativeModuleCacheFolderName / PathFromUtf8(configuration);
}

std::optional<BuildCacheRecord> FindNativeModuleBuildRecord(const std::filesystem::path& root,
                                                            std::string_view configuration,
                                                            std::filesystem::path& outBuildDir)
{
    for (const std::filesystem::path& cacheRoot : CacheRootsOf(root))
    {
        std::filesystem::path buildDir = NativeModuleCacheDir(cacheRoot, configuration) / "build";
        if (std::optional<BuildCacheRecord> record = ReadBuildCacheRecord(buildDir))
        {
            outBuildDir = std::move(buildDir);
            return record;
        }
    }
    outBuildDir.clear();
    return std::nullopt;
}

std::vector<std::string> FindNativeModuleBuildConfigurations(const std::filesystem::path& root)
{
    std::vector<std::string> configurations;
    for (const std::filesystem::path& cacheRoot : CacheRootsOf(root))
    {
        std::error_code ec;
        for (std::filesystem::directory_iterator it(cacheRoot / kNativeModuleCacheFolderName, ec), end;
             !ec && it != end; it.increment(ec))
        {
            std::string configuration = PathToUtf8(it->path().filename());
            if (ReadBuildCacheRecord(it->path() / "build") &&
                std::find(configurations.begin(), configurations.end(), configuration) == configurations.end())
                configurations.push_back(std::move(configuration));
        }
    }
    std::sort(configurations.begin(), configurations.end());
    return configurations;
}

std::optional<BuildCacheRecord> ReadBuildCacheRecord(const std::filesystem::path& dir)
{
    std::ifstream in(dir / kBuildCacheFileName);
    if (!in)
        return std::nullopt;
    BuildCacheRecord record;
    std::getline(in, record.Digest);
    std::getline(in, record.DllPath);
    if (record.DllPath.empty())
        return std::nullopt;
    return record;
}

bool WriteBuildCacheRecord(const std::filesystem::path& dir, const BuildCacheRecord& record)
{
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    std::ofstream out(dir / kBuildCacheFileName, std::ios::trunc);
    if (!out)
        return false;
    out << record.Digest << '\n' << record.DllPath << '\n';
    out.flush();
    return static_cast<bool>(out);
}

std::filesystem::path ReadModuleStamp(const std::filesystem::path& activeDir, std::string_view moduleName)
{
    std::ifstream in(activeDir / PathFromUtf8(std::string(moduleName) + kModuleStampExtension));
    std::string copy;
    if (!in || !std::getline(in, copy))
        return {};
    if (!copy.empty() && copy.back() == '\r')
        copy.pop_back();
    return PathFromUtf8(copy);
}

std::string ToHexDigest(std::uint64_t hash)
{
    char hex[17];
    std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(hash));
    return std::string(hex);
}

} // namespace NativeScripting
} // namespace GameEngine
