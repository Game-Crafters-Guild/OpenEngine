#include "NativeScripting/SdkManifest.h"

#include "Logger/Logger.h"
#include "Platform/Environment.h" // EnvironmentPath
#include "Platform/Process.h" // FindNativeProgramOnPath
#include "Types/FlatMap.h"
#include "Types/ParseNumber.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <array>
#include <fstream>
#include <optional>
#include <sstream>
#include <string_view>
#include <vector>

namespace GameEngine
{
namespace NativeScripting
{

namespace
{
// Parse a key=value text file: trims whitespace, skips blank lines and '#' comments.
FlatMap<std::string, std::string> ParseKeyValue(const std::filesystem::path& path)
{
    FlatMap<std::string, std::string> keyValues;
    std::ifstream in(path);
    if (!in)
        return keyValues;
    std::string line;
    while (std::getline(in, line))
    {
        const std::string_view entry = TrimWhitespaceView(line);
        if (entry.empty() || entry.front() == '#')
            continue;
        const std::size_t equals = entry.find('=');
        if (equals == std::string_view::npos)
            continue;
        keyValues.InsertOrAssign(std::string(TrimWhitespaceView(entry.substr(0, equals))),
                                 std::string(TrimWhitespaceView(entry.substr(equals + 1))));
    }
    return keyValues;
}

// The cmake programs of the CMake installers' default folders, in search order.
#if defined(_WIN32)
constexpr std::array<const char*, 2> kCMakeInstallLocations = {
    "C:\\Program Files\\CMake\\bin\\cmake.exe",
    "C:\\Program Files (x86)\\CMake\\bin\\cmake.exe",
};
#else
constexpr std::array<const char*, 3> kCMakeInstallLocations = {
    "/opt/homebrew/bin/cmake",
    "/usr/local/bin/cmake",
    "/Applications/CMake.app/Contents/bin/cmake",
};
#endif

// The dotnet programs of the .NET installers' default folders, in search order.
#if defined(_WIN32)
constexpr std::array<const char*, 2> kDotnetInstallLocations = {
    "C:\\Program Files\\dotnet\\dotnet.exe",
    "C:\\Program Files (x86)\\dotnet\\dotnet.exe",
};
#else
constexpr std::array<const char*, 3> kDotnetInstallLocations = {
    "/usr/local/share/dotnet/dotnet",
    "/opt/homebrew/bin/dotnet",
    "/usr/local/bin/dotnet",
};
#endif

// The recorded path when it names an existing file, else empty. A line of the manifest can hold any bytes:
// a value that is not UTF-8 names no file.
std::filesystem::path ExistingRecordedPath(const std::string& recordedPath)
{
    std::error_code error;
    if (const std::optional<std::filesystem::path> recorded = PathFromUtf8IfValid(recordedPath);
        recorded && !recorded->empty() && std::filesystem::exists(*recorded, error))
        return *recorded;
    return {};
}

// Append the non-empty fields of a ';'-delimited list, e.g. CMake's INTERFACE_COMPILE_DEFINITIONS.
void AppendSemicolonList(std::string_view value, std::vector<std::string>& out)
{
    for (const std::string_view item : Split(value, ';'))
        if (!item.empty())
            out.emplace_back(item);
}

} // namespace

bool LoadSdkManifest(const std::filesystem::path& sdkRoot,
                     NativeBuildConfig& outConfig,
                     std::string& outError)
{
    const std::filesystem::path manifest = sdkRoot / "nativescripting" / "manifest.txt";
    std::error_code error;
    if (!std::filesystem::exists(manifest, error))
    {
        outError = "SDK manifest not found at " + PathToUtf8(manifest);
        return false;
    }

    const FlatMap<std::string, std::string> keyValues = ParseKeyValue(manifest);
    const auto get = [&keyValues](const char* key) -> std::string {
        const std::string* value = keyValues.Find(key);
        return value ? *value : std::string{};
    };

    // Resolve the essential build inputs (relative to the SDK root). Missing any of these
    // means we cannot build a user DLL at all. cmake is recorded as the dev machine's
    // absolute path; resolve it for THIS machine (PATH / common locations), and fall back
    // to a bare name (the process start searches PATH for it) so a build can still be attempted.
    outConfig.CMakeExe = ResolveCMakeExecutable(get("cmake"));
    if (outConfig.CMakeExe.empty())
        outConfig.CMakeExe = "cmake";
    const std::string includeDir = get("includedir");
    const std::string importLib = get("importlib");
    const std::string interfaceHeader = get("interface");
    if (includeDir.empty() || importLib.empty() || interfaceHeader.empty())
    {
        outError = "SDK manifest is missing includedir / importlib / interface";
        return false;
    }
    const std::optional<std::filesystem::path> stagedAt = PathFromUtf8IfValid(get("sdkfolder"));
    outConfig.InstalledSdk = !stagedAt || !std::filesystem::equivalent(*stagedAt, sdkRoot, error);
    outConfig.EngineInterfaceHeader = sdkRoot / interfaceHeader;
    const std::optional<SdkInterface> numbers = ReadSdkInterface(outConfig.EngineInterfaceHeader);
    if (!numbers)
    {
        outError = DescribeIncompleteSdk(outConfig);
        return false;
    }
    outConfig.Interface = *numbers;
    // The SDK root anchors every engine path below; the generator emits them through
    // the GAMEENGINE_SDK_DIR variable so the persisted user project follows the live
    // SDK instead of pinning this machine's install location.
    outConfig.SdkRoot = sdkRoot;
    outConfig.IncludeDirs.clear();
    outConfig.IncludeDirs.push_back(sdkRoot / includeDir);
    // Transitive include dirs the engine's public headers pull in — vcpkg headers (glm,
    // nlohmann, concurrentqueue, …) and generated headers. These are staged INTO the SDK
    // and recorded SDK-relative; resolving against sdkRoot keeps the SDK self-contained on
    // a machine without the engine source tree. (sdkRoot / abs == abs, so any legacy
    // absolute entries still pass through unchanged.)
    std::vector<std::string> engineIncludes;
    AppendSemicolonList(get("engineincludes"), engineIncludes);
    for (const std::string& dir : engineIncludes)
        outConfig.IncludeDirs.emplace_back(sdkRoot / dir);
    outConfig.EngineImportLib = sdkRoot / importLib;
    outConfig.SdkEntrySource = sdkRoot / get("sdkentry");
    // A failed build names the stamp script and the build lock tool when they are not on disk
    // (NativeScriptManager::BuildOnly).
    const std::string stampScript = get("stampscript");
    outConfig.StampScript = stampScript.empty() ? std::filesystem::path{} : (sdkRoot / stampScript);
    const std::string buildLockTool = get("buildlock");
    outConfig.BuildLockTool = buildLockTool.empty() ? std::filesystem::path{} : (sdkRoot / buildLockTool);

    // Compile definitions: the engine's public interface defs + the always-on globals.
    outConfig.CompileDefinitions.clear();
    outConfig.PackageDefinitions.clear();
    AppendSemicolonList(get("defs"), outConfig.CompileDefinitions);
    AppendSemicolonList(get("globaldefs"), outConfig.CompileDefinitions);
    outConfig.CompileOptions.clear();
    AppendSemicolonList(get("options"), outConfig.CompileOptions);

    // Map the engine's config to a CRT-compatible standalone config for the user DLL.
    // Only Debug uses the MSVC debug CRT (/MDd, iterator-debug); DebugFast/Release/
    // RelWithDebInfo all use the release CRT (/MD), so they map to Release.
    outConfig.Config = (get("config") == "Debug") ? "Debug" : "Release";
    outConfig.MacOSDeploymentTarget = get("macosdeploymenttarget");

    // EditorSDK interface — present only in the editor's staged SDK. Optional:
    // a manifest without it simply cannot build Editor-kind native modules
    // (the editor wiring skips them loudly). Stored into the config as the
    // canonical values; the per-module editor wiring copies them onto
    // Editor-kind module configs and CLEARS them on Runtime/module-project
    // configs, so their marks name no editor.
    outConfig.EditorImportLib.clear();
    outConfig.EditorIncludeDirs.clear();
    if (const std::string editorImportLib = get("editorimportlib"); !editorImportLib.empty())
    {
        outConfig.EditorImportLib = sdkRoot / editorImportLib;
        std::vector<std::string> editorIncludes;
        AppendSemicolonList(get("editorincludes"), editorIncludes);
        for (const std::string& dir : editorIncludes)
            outConfig.EditorIncludeDirs.emplace_back(sdkRoot / dir);
    }

    outConfig.DotnetExe = ResolveDotnetExecutable(get("dotnet"));

    // Scanner is optional — when it is absent, BuildAndLoad runs in macros-only mode (no
    // auto-detection of `: ECS::ComponentBase`).
    const std::string scanner = get("scanner");
    outConfig.ComponentScannerExe = scanner.empty() ? std::filesystem::path{} : (sdkRoot / scanner);
    outConfig.DetectBase = "ComponentBase";

    if (outConfig.ComponentScannerExe.empty())
        Logger::Log::Info("[NativeScripting] SDK manifest has no scanner; user DLLs build in macros-only mode");

    return true;
}

std::string DescribeIncompleteSdk(const NativeBuildConfig& config)
{
    return "The engine's headers for game code are not complete: there is no " + PathToUtf8(config.EngineInterfaceHeader) +
           (config.InstalledSdk ? ". Install the engine again." : ". Build the Editor to its end, and start it again.");
}

std::optional<SdkInterface> ReadSdkInterface(const std::filesystem::path& header)
{
    std::ifstream in(header);
    std::optional<std::uint64_t> engine;
    std::optional<std::uint64_t> editor;
    std::optional<std::uint64_t> scanner;
    for (std::string line; std::getline(in, line);)
    {
        // "#define GE_ENGINE_INTERFACE 0x0123456789abcdefull"
        std::istringstream words(line);
        std::string define;
        std::string name;
        std::string number;
        words >> define >> name >> number;
        constexpr std::string_view kPrefix = "0x";
        constexpr std::string_view kSuffix = "ull";
        constexpr int kHexBase = 16;
        if (define != "#define" || !number.starts_with(kPrefix) || !number.ends_with(kSuffix))
            continue;
        const std::string_view digits(number.data() + kPrefix.size(), number.size() - kPrefix.size() - kSuffix.size());
        const std::optional<std::uint64_t> value = ParseUnsigned(digits, kHexBase);
        if (name == "GE_ENGINE_INTERFACE")
            engine = value;
        else if (name == "GE_EDITOR_INTERFACE")
            editor = value;
        else if (name == "GE_COMPONENT_SCANNER")
            scanner = value;
    }
    if (!engine || !editor || !scanner)
        return std::nullopt;
    return SdkInterface{.Engine = *engine, .Editor = *editor, .ComponentScanner = *scanner};
}

std::filesystem::path ResolveCMakeExecutable(const std::string& recordedPath)
{
    if (std::filesystem::path recorded = ExistingRecordedPath(recordedPath); !recorded.empty())
        return recorded;

    if (std::filesystem::path found = Platform::FindNativeProgramOnPath("cmake"); !found.empty())
        return found;

    std::error_code error;
    for (const char* location : kCMakeInstallLocations)
        if (std::filesystem::exists(location, error))
            return std::filesystem::path(location);

    return {};
}

std::filesystem::path ResolveDotnetExecutable(const std::string& recordedPath)
{
    if (std::filesystem::path recorded = ExistingRecordedPath(recordedPath); !recorded.empty())
        return recorded;

    std::error_code error;
    // DOTNET_ROOT is the .NET host's own install-root override. On machines
    // where PATH lacks dotnet (agent/CI shells, Finder/Dock launches) it is
    // the one explicit signal, so it outranks the PATH scan.
    if (const std::optional<std::filesystem::path> dotnetRoot = Platform::EnvironmentPath("DOTNET_ROOT"))
    {
#if defined(_WIN32)
        const std::filesystem::path candidate = *dotnetRoot / "dotnet.exe";
#else
        const std::filesystem::path candidate = *dotnetRoot / "dotnet";
#endif
        if (std::filesystem::exists(candidate, error))
            return candidate;
    }

    if (std::filesystem::path found = Platform::FindNativeProgramOnPath("dotnet"); !found.empty())
        return found;

#if defined(_WIN32)
    // %ProgramFiles% first (handles non-C: system drives), literal fallbacks
    // for stripped-down environments that lack the env vars.
    for (const char* envName : {"ProgramFiles", "ProgramFiles(x86)"})
        if (const std::optional<std::filesystem::path> programFiles = Platform::EnvironmentPath(envName))
        {
            const std::filesystem::path candidate = *programFiles / "dotnet" / "dotnet.exe";
            if (std::filesystem::exists(candidate, error))
                return candidate;
        }
#endif
    for (const char* location : kDotnetInstallLocations)
        if (std::filesystem::exists(location, error))
            return std::filesystem::path(location);

    return {};
}

} // namespace NativeScripting
} // namespace GameEngine
