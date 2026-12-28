#pragma once

// BuildCacheRecord — the on-disk record of the last successful native user-script
// build ("last_build.txt"), shared by every reader/writer of the format: the
// editor's live build cache (NativeScriptManager), the packaged-game staging steps
// (BuildPipeline / MacBundleAssembler), and the Player's prebuilt-module loader.
// Which engine a module was built for stands in the module itself (ModuleMark.h).

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
namespace NativeScripting
{

// "<digest>\n<dllPath>\n" in <dir>/last_build.txt.
struct BuildCacheRecord
{
    std::string Digest;  // of all that the build read: the engine's interface, the definitions and the sources
    std::string DllPath; // UTF-8 forward-slash path: absolute (editor cache) or projectRoot-relative (packaged game)
};

inline constexpr const char* kBuildCacheFileName = "last_build.txt";

// <cacheRoot>/NativeScripts/<configuration>: the native module cache of one engine build configuration.
// `cacheRoot` is a project's .Cache folder or a package module's CacheDir.
std::filesystem::path NativeModuleCacheDir(const std::filesystem::path& cacheRoot, std::string_view configuration);

// The record of `configuration` that names a DLL under `root` (a project root, whose caches are in
// its .Cache folder, or a package module's CacheDir), and its build folder in `outBuildDir`.
// nullopt, with `outBuildDir` empty, when no cache of that configuration has one.
std::optional<BuildCacheRecord> FindNativeModuleBuildRecord(const std::filesystem::path& root,
                                                            std::string_view configuration,
                                                            std::filesystem::path& outBuildDir);

// The configurations, sorted, whose cache under `root` (as above) has a record that names a DLL.
std::vector<std::string> FindNativeModuleBuildConfigurations(const std::filesystem::path& root);

// nullopt when <dir>/last_build.txt is absent or names no DLL. Digest comparisons and
// the DLL's on-disk existence are the caller's business.
std::optional<BuildCacheRecord> ReadBuildCacheRecord(const std::filesystem::path& dir);

// Writes <dir>/last_build.txt (creating <dir>); false on I/O failure.
bool WriteBuildCacheRecord(const std::filesystem::path& dir, const BuildCacheRecord& record);

// The copy that <activeDir>/<moduleName>.stamp names: the image of the module's newest link, which the
// step after the link copied with its debug data into a folder of its own (StampNativeModule.cmake).
// Empty when there is no stamp.
std::filesystem::path ReadModuleStamp(const std::filesystem::path& activeDir, std::string_view moduleName);

// The extension of the stamp file above: <moduleName>.stamp.
inline constexpr const char* kModuleStampExtension = ".stamp";

// The 16 lowercase hex digits of `hash`: the digests and the stamps that the records store.
std::string ToHexDigest(std::uint64_t hash);

} // namespace NativeScripting
} // namespace GameEngine
