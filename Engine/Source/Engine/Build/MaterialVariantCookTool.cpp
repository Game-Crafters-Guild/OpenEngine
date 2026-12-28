#include "Engine/Build/MaterialVariantCookTool.h"
#include "ShippedMeshLayoutPairs.h"

#include "AssetCore/PathNormalization.h"
#include "Assets/MaterialAsset.h"
#include "Assets/AssetRegistry.h"
#include "Core/ApplicationPaths.h"
#include "Engine/Build/NativeAotProject.h"
#include "Engine/Build/NativeAotPublish.h"
#include "Engine/Rendering/MaterialPrewarmVariants.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/PackageShaderDirs.h"
#include "Engine/Rendering/Pipeline/Nodes/WorldRenderNode.h"
#include "Rendering/Geometry/VertexAttributeFlags.h"
#include "Rendering/Materials/MaterialAlphaMode.h"
#include "Rendering/Materials/MaterialKeywordDerivation.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "Rendering/ShaderCache/ShaderProgramIndex.h"
#include "Scripting/PathResolver.h"
#include "Scripting/ScriptTargetFramework.h"
#include "Types/FlatSet.h"
#include "Types/ParseNumber.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"
#include "Types/Types.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <fstream>
#include <optional>
#include <string_view>
#include <system_error>

namespace GameEngine
{

std::filesystem::path FindMaterialVariantCook()
{
#if defined(_WIN32)
    const std::filesystem::path relative = std::filesystem::path("Tools") / "MaterialVariantCook.exe";
#else
    const std::filesystem::path relative = std::filesystem::path("Tools") / "MaterialVariantCook";
#endif
    return ApplicationPaths::FindFileUpward(ApplicationPaths::GetExecutableDirectory(), relative);
}

std::vector<std::string> DesktopMaterialCookArguments(const DesktopMaterialCookInputs& inputs)
{
    std::vector<std::string> arguments{"--project", PathToUtf8(inputs.ProjectAssets),
                                       "--engine-shaders", PathToUtf8(inputs.EngineShaders),
                                       "--cache", PathToUtf8(inputs.Cache),
                                       "--verify"};
    for (const std::filesystem::path& directory : inputs.PackageShaderDirs)
    {
        arguments.emplace_back("--package-shaders");
        arguments.push_back(PathToUtf8(directory));
    }
    for (const MaterialCookScanRoot& scan : inputs.ScanRoots)
    {
        arguments.emplace_back("--scan");
        arguments.push_back(PathToUtf8(scan.Path));
        arguments.emplace_back("--scan-alias");
        arguments.push_back(scan.Alias);
    }
    if (!inputs.ReuseCache.empty())
    {
        arguments.emplace_back("--reuse-cache");
        arguments.push_back(PathToUtf8(inputs.ReuseCache));
    }
    if (!inputs.WorldPassReach.empty())
    {
        arguments.emplace_back("--world-pass-reach");
        arguments.push_back(PathToUtf8(inputs.WorldPassReach));
    }
    if (!inputs.MeshLayouts.empty())
    {
        arguments.emplace_back("--mesh-layouts");
        arguments.push_back(PathToUtf8(inputs.MeshLayouts));
    }
    if (!inputs.ImportedMaterials.empty())
    {
        arguments.emplace_back("--imported-materials");
        arguments.push_back(PathToUtf8(inputs.ImportedMaterials));
    }
    if (!inputs.Textures.empty())
    {
        arguments.emplace_back("--textures");
        arguments.push_back(PathToUtf8(inputs.Textures));
    }
    return arguments;
}

namespace
{
// True when `pass` is a graph pass of type `type` that the runtime runs. The runtime runs a pass unless its
// "enabled" field is the value false (RenderPipeline).
bool IsEnabledPassOfType(const nlohmann::json& pass, std::string_view type)
{
    if (!pass.is_object() || pass.value("type", std::string()) != type)
        return false;
    const auto enabledField = pass.find("enabled");
    return enabledField == pass.end() || !enabledField->is_boolean() || enabledField->get<bool>();
}

// True when the graph `passes` holds an enabled pass of type `type`.
bool HasPass(const nlohmann::json& passes, std::string_view type)
{
    for (const nlohmann::json& pass : passes)
        if (IsEnabledPassOfType(pass, type))
            return true;
    return false;
}
} // namespace

std::vector<Rendering::WorldPassViewReach> ReadWorldPassViewReach(std::string_view graphJson,
                                                                  const std::unordered_set<std::string>& components)
{
    const nlohmann::json graph = nlohmann::json::parse(graphJson, nullptr, false);
    if (!graph.is_object() || !graph.contains("passes") || !graph["passes"].is_array())
        return {};
    const nlohmann::json& passes = graph["passes"];
    // Each view-state input follows its run-time predicate (Nodes::ReadWorldPassViewState): the effect's component
    // turns it on, and the graph's node publishes what the keyword reads.
    const bool ddgiVolume = components.contains(std::string(kDDGIVolumeComponent));
    Rendering::WorldPassViewReach effects;
    // An active DDGI volume also runs AONode (AONode::IsActiveForView), so either component reaches
    // GTAO when the graph carries an enabled AmbientOcclusion node.
    effects.AmbientOcclusion =
        (components.contains(std::string(kAmbientOcclusionComponent)) || ddgiVolume) && HasPass(passes, "AmbientOcclusion");
    effects.HeightFog =
        components.contains(std::string(kHeightFogComponent)) && HasPass(passes, "HeightFogParamsUpload");
    // Screen-space reflections use all three G-buffer slices; DDGI alone uses NormalRoughness via reach.DDGI.
    effects.Reflections = components.contains(std::string(kScreenSpaceReflectionsComponent));
    effects.DDGI = ddgiVolume && HasPass(passes, "DDGIGen");
    // The ocean's graph node captures the mirror of each view with water (OceanRenderNode).
    effects.PlanarReflectionPass =
        components.contains(std::string(kOceanSurfaceComponent)) && HasPass(passes, "OceanRender");

    std::vector<Rendering::WorldPassViewReach> reaches;
    for (const nlohmann::json& pass : passes)
    {
        if (!IsEnabledPassOfType(pass, "WorldRender"))
            continue;
        Rendering::WorldPassViewReach reach = effects;
        reach.PassKeywords = Engine::Renderer::Pipeline::Nodes::ParseWorldPassKeywords(pass.dump());
        // DDGI replaces the IBL diffuse term, so only an IBL pass takes it.
        reach.DDGI = reach.DDGI && HasKeyword(reach.PassKeywords, Rendering::MaterialKeyword::IBL);
        const bool listed = std::any_of(reaches.begin(), reaches.end(),
                                        [&reach](const Rendering::WorldPassViewReach& listedReach) {
                                            return listedReach.PassKeywords == reach.PassKeywords;
                                        });
        if (!listed)
            reaches.push_back(reach);
    }
    return reaches;
}

std::vector<std::string_view> ReachComponentsNamedIn(std::string_view bytes)
{
    std::vector<std::string_view> names;
    std::string utf16;
    for (const std::string_view name : kWorldPassReachComponents)
    {
        utf16.clear();
        for (const char c : name)
            utf16 += {c, '\0'};
        if (bytes.find(name) != std::string_view::npos || bytes.find(utf16) != std::string_view::npos)
            names.push_back(name);
    }
    return names;
}

void AddEveryReachComponent(std::unordered_set<std::string>& components)
{
    for (const std::string_view name : kWorldPassReachComponents)
        components.emplace(name);
}

namespace
{
// AddReachComponentsOfScripts, for only the binaries whose bytes hold `requiredText` when it is not empty.
bool AddReachComponentsOfBinaries(std::span<const std::filesystem::path> binaries, std::string_view requiredText,
                                  std::unordered_set<std::string>& components, std::filesystem::path& unread)
{
    String bytes;
    for (const std::filesystem::path& binary : binaries)
    {
        if (!ReadFileTextShared(binary, bytes))
        {
            unread = binary;
            AddEveryReachComponent(components);
            return false;
        }
        if (std::string_view(bytes).find(requiredText) == std::string_view::npos)
            continue;
        for (const std::string_view name : ReachComponentsNamedIn(bytes))
            components.emplace(name);
    }
    return true;
}
} // namespace

bool AddReachComponentsOfScripts(std::span<const std::filesystem::path> binaries,
                                 std::unordered_set<std::string>& components, std::filesystem::path& unread)
{
    return AddReachComponentsOfBinaries(binaries, {}, components, unread);
}

bool AddReachComponentsOfLinkedAssemblies(std::span<const std::filesystem::path> assemblies,
                                          std::unordered_set<std::string>& components, std::filesystem::path& unread)
{
    // An assembly reference holds the referenced assembly's name, without the file extension.
    std::string_view bindings = ScriptingPaths::kScriptBindingsAssemblyFileName;
    bindings.remove_suffix(std::string_view(".dll").size());
    return AddReachComponentsOfBinaries(assemblies, bindings, components, unread);
}

std::string AddExportScriptReach(const ExportScriptFiles& files,
                                 const std::unordered_set<std::string>& publishComponents,
                                 const std::filesystem::path& publishUnread,
                                 std::unordered_set<std::string>& components)
{
    const std::string_view unfound = files.Unfound;
    std::filesystem::path unread;
    if (AddReachComponentsOfScripts(files.Files, components, unread))
        AddReachComponentsOfLinkedAssemblies(files.LinkedAssemblies, components, unread);
    components.insert(publishComponents.begin(), publishComponents.end());
    if (unread.empty())
        unread = publishUnread;
    if (unfound.empty() && unread.empty())
        return {};
    AddEveryReachComponent(components);
    std::string effects;
    for (const std::string_view name : kWorldPassReachComponents)
        effects += (effects.empty() ? "" : ", ") + std::string(name);
    const std::string because =
        unfound.empty()
            ? "it cannot read the script file '" + PathToUtf8(unread) +
                  "'. To ship only the effects the game names: when the file is one that the editor builds from the "
                  "game's scripts, build the scripts in the editor and export again; when it is a source file or a "
                  "header of the game's Player, check that it exists and can be read, then export again; when it is a "
                  "package's file, reinstall the package; when it is the export's own compile output, report it as a "
                  "fault of the engine."
            : "it finds no built binary of the code module '" + std::string(unfound) +
                  "'. Build the scripts in the editor, or reinstall the package that holds the module, then export "
                  "again.";
    return "The export ships the material programs of every effect that a script can turn on (" + effects +
           "), because " + because;
}

std::filesystem::path NativeAotCompiledScripts(const std::filesystem::path& aotProjectDir)
{
    // The intermediate folder that the publish is told; ILC reads the assembly from there.
    return aotProjectDir / NativeAotIntermediateFolder() / PathFromUtf8(std::string(kNativeAotProjectName) + ".dll");
}

std::vector<std::filesystem::path> ManagedScriptAssemblies(const ScriptAssemblyPlaces& places)
{
    if (!places.NativeAotProjectDir.empty())
    {
        std::vector<std::filesystem::path> assemblies = {NativeAotCompiledScripts(places.NativeAotProjectDir)};
        assemblies.insert(assemblies.end(), places.PrebuiltPackageAssemblies.begin(),
                          places.PrebuiltPackageAssemblies.end());
        return assemblies;
    }
    std::vector<std::filesystem::path> assemblies;
    const std::filesystem::path projectAssembly = places.ProjectAssemblyDir / ScriptingPaths::kScriptsAssemblyFileName;
    std::error_code ec;
    if (places.HasProjectScripts ||
        (!places.ProjectAssemblyDir.empty() && std::filesystem::is_regular_file(projectAssembly, ec)))
        assemblies.push_back(projectAssembly);
    for (const std::string& name : places.PackageAssemblyNames)
        assemblies.push_back(places.PackageAssembliesDir / PathFromUtf8(name + ".dll"));
    return assemblies;
}

namespace
{
// The header names of the #include lines in `text`, each with true when the name is in quotes.
std::vector<std::pair<std::string_view, bool>> IncludedHeaderNames(std::string_view text)
{
    const auto skipBlanks = [](std::string_view& line) {
        line.remove_prefix(std::min(line.find_first_not_of(" \t"), line.size()));
    };
    std::vector<std::pair<std::string_view, bool>> names;
    for (std::string_view line : Split(text, '\n'))
    {
        skipBlanks(line);
        if (!line.starts_with('#'))
            continue;
        line.remove_prefix(1);
        skipBlanks(line);
        if (!line.starts_with("include"))
            continue;
        line.remove_prefix(std::string_view("include").size());
        skipBlanks(line);
        if (line.empty() || (line[0] != '"' && line[0] != '<'))
            continue;
        const bool quoted = line[0] == '"';
        const size_t close = line.find(quoted ? '"' : '>', 1);
        if (close != std::string_view::npos)
            names.emplace_back(line.substr(1, close - 1), quoted);
    }
    return names;
}

// The header that `#include` of `name` in `includer` finds as the Player's compile does: a quoted name in the
// includer's folder first, then in each of `includeDirs`. Empty when none holds it: an engine or a system header,
// which the compile finds in its other include folders.
std::filesystem::path FindIncludedHeader(const std::filesystem::path& includer, std::string_view name, bool quoted,
                                         std::span<const std::filesystem::path> includeDirs)
{
    const std::filesystem::path relative = PathFromUtf8(name);
    std::error_code ec;
    if (quoted && std::filesystem::is_regular_file(includer.parent_path() / relative, ec))
        return (includer.parent_path() / relative).lexically_normal();
    for (const std::filesystem::path& folder : includeDirs)
        if (std::filesystem::is_regular_file(folder / relative, ec))
            return (folder / relative).lexically_normal();
    return {};
}

// The key of `file` in the set of listed files: its canonical path, so that a folder link to a folder above it does
// not list a file again.
std::string ListedFileKey(const std::filesystem::path& file)
{
    std::error_code ec;
    const std::filesystem::path canonical = std::filesystem::weakly_canonical(file, ec);
    return PathToUtf8(ec ? file.lexically_normal() : canonical);
}

// Adds to `files` the Player sources and each header that they include, directly or through other headers
// (FindIncludedHeader). The include folders are those that hold a Player header, as the generated Player project
// lists them.
void AddPlayerSourcesAndHeaders(std::span<const std::filesystem::path> sources,
                                std::vector<std::filesystem::path>& files)
{
    std::vector<std::filesystem::path> includeDirs;
    std::unordered_set<std::string> listed;
    const size_t first = files.size();
    for (const std::filesystem::path& source : sources)
    {
        if (source.extension() == ".h" &&
            std::find(includeDirs.begin(), includeDirs.end(), source.parent_path()) == includeDirs.end())
            includeDirs.push_back(source.parent_path());
        if (listed.insert(ListedFileKey(source)).second)
            files.push_back(source);
    }
    String text;
    for (size_t index = first; index < files.size(); ++index)
    {
        const std::filesystem::path file = files[index];
        if (!ReadFileTextShared(file, text))
            continue;
        for (const auto& [name, quoted] : IncludedHeaderNames(text))
        {
            std::filesystem::path header = FindIncludedHeader(file, name, quoted, includeDirs);
            if (!header.empty() && listed.insert(ListedFileKey(header)).second)
                files.push_back(std::move(header));
        }
    }
}

// Every .dll of the Dependencies folder beside a development export's scripts assembly in `projectAssemblyDir`: the
// NuGet assemblies that the scripts link. `<folder>/*.dll` when the folder cannot be listed: no file has that name, so
// the read counts it as unread.
std::vector<std::filesystem::path> LinkedScriptAssemblies(const std::filesystem::path& projectAssemblyDir)
{
    const std::filesystem::path folder = projectAssemblyDir / ScriptingPaths::kScriptDependenciesFolderName;
    std::error_code ec;
    if (projectAssemblyDir.empty() || (!std::filesystem::exists(folder, ec) && !ec))
        return {};
    std::vector<std::filesystem::path> assemblies;
    for (std::filesystem::directory_iterator entry(folder, ec), end; !ec && entry != end; entry.increment(ec))
        if (LowerCaseExtension(entry->path()) == ".dll")
            assemblies.push_back(entry->path());
    if (ec)
        return {folder / "*.dll"};
    std::sort(assemblies.begin(), assemblies.end());
    return assemblies;
}
} // namespace

ExportScriptFiles ExportScriptFilesToRead(const ExportScriptCode& code)
{
    ExportScriptFiles result;
    for (const ExportNativeModule& module : code.NativeModules)
    {
        result.Files.insert(result.Files.end(), module.Binaries.begin(), module.Binaries.end());
        if (result.Unfound.empty() && (module.Binaries.empty() || module.RecordPathUnreadable))
            result.Unfound = module.Name;
    }
    if (code.Managed)
    {
        for (std::filesystem::path& assembly : ManagedScriptAssemblies(*code.Managed))
            result.Files.push_back(std::move(assembly));
        result.LinkedAssemblies = LinkedScriptAssemblies(code.Managed->ProjectAssemblyDir);
    }
    AddPlayerSourcesAndHeaders(code.PlayerSources, result.Files);
    return result;
}

std::vector<Rendering::MaterialBuildContext::AssetSourceRoot> MaterialCookAssetSourceRoots(
    const std::filesystem::path& project, std::span<const MaterialCookScanRoot> scanRoots)
{
    std::vector<Rendering::MaterialBuildContext::AssetSourceRoot> roots;
    roots.push_back({std::string(kAssetSourceAliasProject), AssetPaths::NormalizeMountRoot(project)});
    for (const MaterialCookScanRoot& scan : scanRoots)
        roots.push_back({scan.Alias, AssetPaths::NormalizeMountRoot(scan.Path)});
    return roots;
}

DesktopMaterialCookInputs ExportMaterialCookInputs(const std::filesystem::path& contentRoot,
                                                   const std::filesystem::path& projectRoot,
                                                   const std::vector<MaterialCookScanRoot>& packageRoots)
{
    DesktopMaterialCookInputs inputs;
    inputs.ProjectAssets = contentRoot / "Assets";
    inputs.EngineShaders = inputs.ProjectAssets / "Shaders";
    for (const MaterialCookScanRoot& package : packageRoots)
    {
        std::error_code ec;
        if (std::filesystem::is_directory(package.Path / "Shaders", ec))
            inputs.PackageShaderDirs.push_back(package.Path / "Shaders");
        inputs.ScanRoots.push_back(package);
    }
    AppendStagedModuleShaderDirs(inputs.EngineShaders, inputs.PackageShaderDirs);
    inputs.Cache = projectRoot / ".Build" / "MaterialVariantCook";
    return inputs;
}

namespace
{
constexpr const char* kMaterialCookRecordFileName = "cook-record.txt";
constexpr std::string_view kMaterialCookRecordHeader = "material-cook-record";
constexpr std::string_view kPackageRow = "package";
constexpr std::string_view kFailedRow = "failed";
constexpr std::string_view kWorldPassReachRow = "world-pass-reach";
constexpr std::string_view kMeshLayoutsRow = "mesh-layouts";
constexpr std::string_view kImportedMaterialsRow = "imported-materials";

// `text` with each byte that does not start a well-formed UTF-8 character replaced by U+FFFD.
std::string WithValidUtf8(std::string_view text)
{
    if (IsValidUtf8(text))
        return std::string(text);
    constexpr std::string_view kReplacementCharacter = "\xEF\xBF\xBD";
    constexpr std::size_t kLongestCharacter = 4;
    std::string valid;
    std::size_t at = 0;
    while (at < text.size())
    {
        std::size_t length = 1;
        while (length <= kLongestCharacter && at + length <= text.size() && !IsValidUtf8(text.substr(at, length)))
            ++length;
        if (length > kLongestCharacter || at + length > text.size())
        {
            valid += kReplacementCharacter;
            ++at;
            continue;
        }
        valid += text.substr(at, length);
        at += length;
    }
    return valid;
}

// `text` as one field of a record row: a tab or a line break becomes a space, and the field is UTF-8.
std::string RecordField(std::string text)
{
    std::ranges::replace_if(text, [](char c) { return c == '\t' || c == '\r' || c == '\n'; }, ' ');
    return WithValidUtf8(text);
}

// A record line without the carriage return that a CRLF file adds.
std::string_view WithoutCarriageReturn(std::string_view line)
{
    return line.ends_with('\r') ? line.substr(0, line.size() - 1) : line;
}

// The materials of `failures` that did not load or prepare, in record order, each once:
// `<material>: <reason>`.
std::vector<std::string> UnloadedCookMaterials(const std::vector<MaterialCookFailure>& failures)
{
    std::vector<std::string> materials;
    std::vector<std::string> lines;
    for (const MaterialCookFailure& failure : failures)
    {
        if (!failure.Variant.empty() || std::ranges::find(materials, failure.Material) != materials.end())
            continue;
        materials.push_back(failure.Material);
        lines.push_back(failure.Material + ": " + failure.Reason);
    }
    return lines;
}

// The first of the errors in `text`, which are joined with "; ".
std::string_view FirstError(std::string_view text)
{
    if (const std::size_t end = text.find("; "); end != std::string_view::npos)
        text.remove_suffix(text.size() - end);
    return TrimWhitespaceView(text);
}

// The compiler's message in a failed variant's `reason`, at most 300 characters: the text after
// ShaderCompileService's head ("shaderc:" or "slang lane:", its line end a space in the record), else the first
// error. MaterialBuildService's hint follows it when there is one.
std::string FirstCompilerMessage(std::string_view reason)
{
    constexpr std::size_t kMessageChars = 300;
    std::string_view hint;
    if (const std::size_t at = reason.find("; Hint: "); at != std::string_view::npos)
    {
        hint = reason;
        hint.remove_prefix(at + 2);
        hint = FirstError(hint);
    }
    for (const std::string_view head : {std::string_view("shaderc: "), std::string_view("slang lane: ")})
    {
        if (const std::size_t at = reason.find(head); at != std::string_view::npos)
        {
            reason.remove_prefix(at + head.size());
            break;
        }
    }
    reason = FirstError(reason);
    std::string message = reason.size() <= kMessageChars
                              ? std::string(reason)
                              : WithValidUtf8(std::string(reason.substr(0, kMessageChars))) + "...";
    if (!hint.empty())
        message += " " + std::string(hint);
    return message;
}

// The materials of `failures` with failed variants, in record order, each once with its failed variants and
// the first compiler message of its first failure that has one: `<material> [<variant>, <variant>]: <message>`.
std::vector<std::string> FailedCookMaterials(const std::vector<MaterialCookFailure>& failures)
{
    std::vector<std::string> materials;
    std::vector<std::vector<std::string>> variants;
    std::vector<std::string> messages;
    for (const MaterialCookFailure& failure : failures)
    {
        if (failure.Variant.empty())
            continue;
        const auto found = std::ranges::find(materials, failure.Material);
        if (found == materials.end())
        {
            materials.push_back(failure.Material);
            variants.push_back({failure.Variant});
            messages.push_back(FirstCompilerMessage(failure.Reason));
            continue;
        }
        const std::size_t index = static_cast<std::size_t>(found - materials.begin());
        std::vector<std::string>& list = variants[index];
        if (std::ranges::find(list, failure.Variant) == list.end())
            list.push_back(failure.Variant);
        if (messages[index].empty())
            messages[index] = FirstCompilerMessage(failure.Reason);
    }
    for (std::size_t i = 0; i < materials.size(); ++i)
    {
        materials[i] += " [" + Join(variants[i], ", ") + "]";
        if (!messages[i].empty())
            materials[i] += ": " + messages[i];
    }
    return materials;
}

// Appends `lines` to `message`, one indented line each: at most 5, then the count of the rest and the
// record at `recordPath`, which lists them all.
void AppendListedMaterials(std::string& message, const std::vector<std::string>& lines,
                           const std::filesystem::path& recordPath)
{
    constexpr std::size_t kListedMaterials = 5;
    for (std::size_t i = 0; i < lines.size() && i < kListedMaterials; ++i)
        message += "\n  " + lines[i];
    if (lines.size() > kListedMaterials)
        message += "\n  and " + std::to_string(lines.size() - kListedMaterials) + " more, all listed in '" +
                   PathToUtf8(recordPath) + "'";
}

// The warning of a cook into `cookCache` that exited `exitCode` != 0: the failed materials of its record,
// grouped and capped, else what ships and the cook's last output.
std::string DescribeFailedCook(const std::filesystem::path& cookCache, int exitCode,
                               const std::optional<MaterialCookRecord>& record, std::string_view outputTail)
{
    std::string message = "MaterialVariantCook failed (exit " + std::to_string(exitCode) + ")";
    if (!record)
        return message + " before it wrote its record; the export ships no cooked shader package, and the game "
                         "compiles every material on first use:\n" + std::string(outputTail);
    const std::vector<std::string> unloaded = UnloadedCookMaterials(record->Failures);
    const std::vector<std::string> failed = FailedCookMaterials(record->Failures);
    if (unloaded.empty() && failed.empty())
        return message + "; the export ships the variants it cooked, and the game compiles the rest on first "
                         "use:\n" + std::string(outputTail);
    if (!unloaded.empty())
    {
        message += "; the cook could not load or prepare these materials. Fix each material, then export again:";
        AppendListedMaterials(message, unloaded, cookCache / kMaterialCookRecordFileName);
    }
    if (!failed.empty())
    {
        message += unloaded.empty() ? "; these" : "\nThese";
        message += " materials compile when the game first draws them:";
        AppendListedMaterials(message, failed, cookCache / kMaterialCookRecordFileName);
    }
    return message;
}

// Writes `text` to `path` through a temporary sibling, so a reader never sees a part of it.
bool PublishTextFile(const std::filesystem::path& path, const std::string& text)
{
    std::error_code ec;
    std::filesystem::create_directories(FileSystem::ExtendedLengthPath(path.parent_path()), ec);
    return FileSystem::ReplaceFileContents(path, text);
}

// The reach file: one line for each world pass,
// "<pass keywords in hexadecimal> <ambient occlusion> <height fog> <reflections> <DDGI> <planar reflection pass>",
// each input 0 or 1.
std::string FormatWorldPassViewReach(const std::vector<Rendering::WorldPassViewReach>& reaches)
{
    std::string text;
    for (const Rendering::WorldPassViewReach& reach : reaches)
    {
        char hex[16] = {};
        const char* end = std::to_chars(hex, hex + sizeof(hex), static_cast<uint64_t>(reach.PassKeywords), 16).ptr;
        text.append(hex, static_cast<size_t>(end - hex));
        for (const bool input :
             {reach.AmbientOcclusion, reach.HeightFog, reach.Reflections, reach.DDGI, reach.PlanarReflectionPass})
            text += input ? " 1" : " 0";
        text += '\n';
    }
    return text;
}

// True when `inputs` is " <0|1> <0|1> <0|1> <0|1> <0|1>": the five inputs of a reach line after its keywords.
bool IsWorldPassViewReachInputs(std::string_view inputs)
{
    constexpr size_t kInputCount = 5;
    if (inputs.size() != kInputCount * 2)
        return false;
    for (size_t i = 0; i < inputs.size(); i += 2)
        if (inputs[i] != ' ' || (inputs[i + 1] != '0' && inputs[i + 1] != '1'))
            return false;
    return true;
}

// The reaches in `text` (FormatWorldPassViewReach). Empty, with `error` naming the line, when a line does not parse
// or its pass keywords hold a view state keyword (kWorldPassViewStateKeywords), which no world pass declares.
std::vector<Rendering::WorldPassViewReach> ParseWorldPassViewReach(std::string_view text, std::string& error)
{
    std::vector<Rendering::WorldPassViewReach> reaches;
    while (!text.empty())
    {
        const size_t lineEnd = text.find('\n');
        const std::string_view line = text.substr(0, lineEnd);
        text = lineEnd == std::string_view::npos ? std::string_view{} : text.substr(lineEnd + 1);
        if (line.empty())
            continue;
        const size_t keywordsEnd = std::min(line.find(' '), line.size());
        const std::optional<uint64_t> keywords = ParseUnsigned(line.substr(0, keywordsEnd), 16);
        const std::string_view inputs = line.substr(keywordsEnd);
        if (!keywords || !IsWorldPassViewReachInputs(inputs))
        {
            error = "world pass view reach line '" + std::string(line) +
                    "' is not '<keywords> <0|1> <0|1> <0|1> <0|1> <0|1>'. Export again: the export writes this file "
                    "before each cook.";
            return {};
        }
        const auto passKeywords = static_cast<Rendering::MaterialKeyword>(*keywords);
        // A bit that no MaterialKeyword names passes: no define reads it, so its rows compile the named bits' programs
        // again under keys that no draw asks for. Only a file that the export did not write holds such a bit.
        if ((passKeywords & Rendering::kWorldPassViewStateKeywords) != Rendering::MaterialKeyword::None)
        {
            error = "world pass view reach line '" + std::string(line) +
                    "' holds a view state keyword, which no world pass declares. Export again: the export writes "
                    "this file before each cook.";
            return {};
        }
        reaches.push_back({.PassKeywords = passKeywords,
                           .AmbientOcclusion = inputs[1] == '1',
                           .HeightFog = inputs[3] == '1',
                           .Reflections = inputs[5] == '1',
                           .DDGI = inputs[7] == '1',
                           .PlanarReflectionPass = inputs[9] == '1'});
    }
    return reaches;
}
} // namespace

bool WriteMaterialCookRecord(const std::filesystem::path& cookCache, const MaterialCookRecord& record,
                             std::string& error)
{
    FlatSet<std::string> listed;
    std::string text = std::string(kMaterialCookRecordHeader) + '\n';
    for (const std::filesystem::path& package : record.Packages)
    {
        const std::string path = RecordField(PathToUtf8(package));
        if (listed.Insert(path))
            text += std::string(kPackageRow) + '\t' + path + '\n';
    }
    for (const MaterialCookFailure& failure : record.Failures)
        text += std::string(kFailedRow) + '\t' + RecordField(failure.Material) + '\t' + RecordField(failure.Variant) +
                '\t' + RecordField(failure.Reason) + '\n';
    if (!record.WorldPassReach.empty())
        text += std::string(kWorldPassReachRow) + '\t' + RecordField(PathToUtf8(record.WorldPassReach)) + '\n';
    if (!record.MeshLayouts.empty())
        text += std::string(kMeshLayoutsRow) + '\t' + RecordField(PathToUtf8(record.MeshLayouts)) + '\n';
    if (!record.ImportedMaterials.empty())
        text += std::string(kImportedMaterialsRow) + '\t' + RecordField(PathToUtf8(record.ImportedMaterials)) + '\n';

    const std::filesystem::path path = cookCache / kMaterialCookRecordFileName;
    if (!PublishTextFile(path, text))
    {
        error = "Could not write the material cook record '" + PathToUtf8(path) +
                "'. Free disk space or make the folder writable, then export again.";
        return false;
    }
    return true;
}

bool WriteWorldPassViewReach(const std::filesystem::path& path,
                             const std::vector<Rendering::WorldPassViewReach>& reaches, std::string& error)
{
    if (!PublishTextFile(path, FormatWorldPassViewReach(reaches)))
    {
        error = "Could not write the world passes for the material cook to '" + PathToUtf8(path) +
                "'. Free disk space or make the folder writable, then export again.";
        return false;
    }
    return true;
}

std::vector<Rendering::WorldPassViewReach> ReadWorldPassViewReachFile(const std::filesystem::path& path,
                                                                      std::string& error)
{
    error.clear();
    String text;
    if (!ReadFileTextShared(path, text))
    {
        error = "Could not read the world passes for the material cook from '" + PathToUtf8(path) +
                "'. Export again: the export writes this file before each cook.";
        return {};
    }
    std::vector<Rendering::WorldPassViewReach> reaches = ParseWorldPassViewReach(text, error);
    if (!error.empty())
        error = "'" + PathToUtf8(path) + "': " + error;
    return reaches;
}

std::optional<MaterialCookRecord> ReadMaterialCookRecord(const std::filesystem::path& cookCache)
{
    String text;
    if (!ReadFileTextShared(cookCache / kMaterialCookRecordFileName, text) || !IsValidUtf8(text))
        return std::nullopt;
    const std::vector<std::string_view> lines = Split(text, '\n');
    if (lines.empty() || WithoutCarriageReturn(lines.front()) != kMaterialCookRecordHeader)
        return std::nullopt;
    MaterialCookRecord record;
    for (std::size_t lineIndex = 1; lineIndex < lines.size(); ++lineIndex)
    {
        const std::string_view line = WithoutCarriageReturn(lines[lineIndex]);
        if (line.empty())
            continue;
        const std::vector<std::string_view> fields = Split(line, '\t');
        if (fields.size() == 2 && fields[0] == kPackageRow)
            record.Packages.push_back(PathFromUtf8(fields[1]));
        else if (fields.size() == 4 && fields[0] == kFailedRow)
            record.Failures.push_back({std::string(fields[1]), std::string(fields[2]), std::string(fields[3])});
        else if (fields.size() == 2 && fields[0] == kWorldPassReachRow)
            record.WorldPassReach = PathFromUtf8(fields[1]);
        else if (fields.size() == 2 && fields[0] == kMeshLayoutsRow)
            record.MeshLayouts = PathFromUtf8(fields[1]);
        else if (fields.size() == 2 && fields[0] == kImportedMaterialsRow)
            record.ImportedMaterials = PathFromUtf8(fields[1]);
        else
            return std::nullopt;
    }
    return record;
}

void RemoveMaterialCookOutputs(const std::filesystem::path& cookCache)
{
    std::error_code ec;
    std::filesystem::path extended;
    for (const std::filesystem::path& output :
         {cookCache / kMaterialCookRecordFileName, cookCache / Rendering::kShaderProgramIndexFileName})
        std::filesystem::remove(FileSystem::SystemPathOf(output, extended), ec);
    FileSystem::RemoveOrphanedTemporaryFiles(cookCache, kMaterialCookRecordFileName);
}

MaterialCookOutcome ReadMaterialCookOutcome(const std::filesystem::path& cookCache, int exitCode,
                                            std::string_view outputTail)
{
    MaterialCookOutcome outcome;
    outcome.Record = ReadMaterialCookRecord(cookCache);
    if (exitCode != 0)
    {
        outcome.Warning = DescribeFailedCook(cookCache, exitCode, outcome.Record, outputTail);
        return outcome;
    }
    if (!outcome.Record)
        outcome.Error = "MaterialVariantCook exited 0 and wrote no readable record '" +
                        PathToUtf8(cookCache / kMaterialCookRecordFileName) +
                        "', so the export cannot tell which shader packages to ship. The cook tool does not match "
                        "this Editor: build the Editor target again, which builds the tool, then export.";
    return outcome;
}

bool StageCookedShaderPackages(const std::vector<std::filesystem::path>& packages,
                               const std::filesystem::path& cookCache, const std::filesystem::path& bundleCache,
                               std::string& error)
{
    const std::filesystem::path cacheRoot = cookCache.lexically_normal();
    for (const std::filesystem::path& package : packages)
    {
        const std::filesystem::path relative = package.lexically_normal().lexically_relative(cacheRoot);
        if (relative.empty() || *relative.begin() == "..")
        {
            error = "The material cook named the shader package '" + PathToUtf8(package) +
                    "', which is outside its cache '" + PathToUtf8(cookCache) +
                    "'. Build the Editor target again, which builds the cook tool, then export.";
            return false;
        }
        std::error_code ec;
        if (!std::filesystem::is_regular_file(package, ec))
        {
            error = "The material cook listed the shader package '" + PathToUtf8(package) +
                    "', which is not on disk. Export again to cook it.";
            return false;
        }
        const std::filesystem::path destination = bundleCache / relative;
        std::filesystem::create_directories(destination.parent_path(), ec);
        if (!ec)
            std::filesystem::copy_file(package, destination, std::filesystem::copy_options::overwrite_existing, ec);
        if (ec)
        {
            error = "Could not copy the cooked shader package '" + PathToUtf8(package) + "' to '" +
                    PathToUtf8(destination) + "': " + ec.message() +
                    ". Free disk space or make the export folder writable, then export again.";
            return false;
        }
    }
    // The program index names the packages of the variants this cook listed, so it ships with them.
    const std::filesystem::path index = cookCache / Rendering::kShaderProgramIndexFileName;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(index, ec))
        return true;
    std::filesystem::create_directories(bundleCache, ec);
    if (!ec)
        std::filesystem::copy_file(index, bundleCache / Rendering::kShaderProgramIndexFileName,
                                   std::filesystem::copy_options::overwrite_existing, ec);
    if (ec)
    {
        error = "Could not copy the material cook's program index '" + PathToUtf8(index) + "' to '" +
                PathToUtf8(bundleCache) + "': " + ec.message() +
                ". Free disk space or make the export folder writable, then export again.";
        return false;
    }
    return true;
}

namespace
{
// True when @p folder is @p root or a folder inside it.
bool IsSameOrInside(const std::filesystem::path& folder, const std::filesystem::path& root)
{
    const std::filesystem::path relative = folder.lexically_normal().lexically_relative(root.lexically_normal());
    return !relative.empty() && *relative.begin() != "..";
}
} // namespace

std::vector<std::filesystem::path> DesktopShaderPackageRoots(const DesktopMaterialCookInputs& inputs)
{
    std::vector<std::filesystem::path> candidates{inputs.EngineShaders};
    candidates.insert(candidates.end(), inputs.PackageShaderDirs.begin(), inputs.PackageShaderDirs.end());
    candidates.push_back(inputs.Cache);
    candidates.push_back(inputs.ReuseCache);
    std::vector<std::filesystem::path> roots;
    for (const std::filesystem::path& candidate : candidates)
    {
        if (candidate.empty() ||
            std::ranges::any_of(roots, [&](const std::filesystem::path& root) { return IsSameOrInside(candidate, root); }))
            continue;
        std::erase_if(roots, [&](const std::filesystem::path& root) { return IsSameOrInside(root, candidate); });
        roots.push_back(candidate);
    }
    return roots;
}

std::string ImportedMeshMaterialName(MaterialAlphaMode alphaMode)
{
    switch (alphaMode)
    {
    case MaterialAlphaMode::Mask: return "engine-default-pbr-mask";
    case MaterialAlphaMode::Blend: return "engine-default-pbr-blend";
    case MaterialAlphaMode::Opaque: break;
    }
    return "engine-default-pbr";
}

namespace
{
// True when `document` composes the programs of its alpha mode's stand-in (kImportedMeshMaterialTargets). The stand-in
// cooks both vertex color forms, so `ignoreVertexColor` does not matter here.
bool ComposesAsStandIn(const MaterialDocument& document)
{
    MaterialDocument standIn = MaterialDocument::CreateDefaultPBR("Default");
    standIn.alphaMode = document.alphaMode;
    return Engine::Renderer::DeriveBaseVariantKey(document) == Engine::Renderer::DeriveBaseVariantKey(standIn);
}
} // namespace

std::string ImportedMeshMaterialName(const MaterialDocument& document)
{
    std::string name = ImportedMeshMaterialName(document.alphaMode);
    if (ComposesAsStandIn(document))
        return name;
    std::array<char, 16> keywords{};
    const auto keywordBits = static_cast<uint64_t>(Engine::Renderer::DeriveBaseVariantKey(document).materialKeywords);
    char* end = std::to_chars(keywords.data(), keywords.data() + keywords.size(), keywordBits, 16).ptr;
    name += '-';
    name.append(keywords.data(), end);
    if (document.ignoreVertexColor)
        name += "-no-vertex-color";
    return name;
}

std::filesystem::path WriteImportedMaterialTargets(const std::filesystem::path& folder,
                                                   std::span<const MaterialDocument> documents, std::string& error)
{
    error.clear();
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
    std::vector<std::string> written;
    for (const MaterialDocument& document : documents)
    {
        const std::string name = ImportedMeshMaterialName(document);
        if (ComposesAsStandIn(document) || std::ranges::find(written, name) != written.end())
            continue;
        // The textures change no program, and the model's embedded references mean nothing outside the model.
        MaterialDocument target = document;
        target.textures.clear();
        std::filesystem::create_directories(folder, ec);
        const std::filesystem::path path = folder / (name + ".material");
        if (!PublishTextFile(path, SerializeMaterialDocument(target).dump(2) + '\n'))
        {
            error = "Failed to write the imported material target '" + PathToUtf8(path) +
                    "'; a desktop game compiles its programs at first draw, and a web game draws nothing with "
                    "it. Check that the folder is writable.";
            return {};
        }
        written.push_back(name);
    }
    return written.empty() ? std::filesystem::path() : folder;
}

namespace
{
// True when the cook's fixed table already holds `layout`'s rows.
bool IsPrewarmMeshLayout(Rendering::VertexAttributeFlags layout)
{
    return std::ranges::find(Engine::Renderer::kPrewarmMeshLayouts, layout) !=
           std::end(Engine::Renderer::kPrewarmMeshLayouts);
}

// `material` on `meshLayout` as the material draws it, when the cook's fixed table lacks that layout.
void AddExtraPair(std::vector<MeshLayoutPair>& pairs, const MeshLayoutMaterial& material,
                  Rendering::VertexAttributeFlags meshLayout)
{
    const Rendering::VertexAttributeFlags layout =
        Rendering::MaterialVertexFlags(meshLayout, material.IgnoresVertexColor);
    if (layout != Rendering::VertexAttributeFlags::None && !IsPrewarmMeshLayout(layout))
        pairs.push_back({material.Material, layout});
}

// The pairs file: one line for each pair, "<layout in hexadecimal>\t<material>".
std::string FormatMeshLayoutPairs(const std::vector<MeshLayoutPair>& pairs)
{
    std::string text;
    for (const MeshLayoutPair& pair : pairs)
    {
        char hex[16] = {};
        const char* end = std::to_chars(hex, hex + sizeof(hex), static_cast<uint32_t>(pair.Layout), 16).ptr;
        text.append(hex, static_cast<size_t>(end - hex));
        text += '\t';
        text += pair.Material;
        text += '\n';
    }
    return text;
}

// The pairs in `text` (FormatMeshLayoutPairs). Empty, with `error` naming the line, when a line does not parse.
std::vector<MeshLayoutPair> ParseMeshLayoutPairs(std::string_view text, std::string& error)
{
    std::vector<MeshLayoutPair> pairs;
    for (std::string_view line : Split(text, '\n'))
    {
        // A line of a CRLF file ends in a carriage return that is not part of the material name.
        if (line.ends_with('\r'))
            line.remove_suffix(1);
        if (line.empty())
            continue;
        const size_t tab = line.find('\t');
        const std::optional<uint64_t> layout =
            tab == std::string_view::npos ? std::nullopt : ParseUnsigned(line.substr(0, tab), 16);
        if (!layout || *layout == 0 || *layout > UINT32_MAX || tab + 1 == line.size())
        {
            error = "mesh layout line '" + std::string(line) +
                    "' is not '<layout>\\t<material>'. Export again: the export writes this file before each cook.";
            return {};
        }
        // Every flag through HasUV7; a mesh always has a position.
        constexpr uint64_t kKnownLayoutBits = (static_cast<uint64_t>(Rendering::VertexAttributeFlags::HasUV7) << 1) - 1;
        if ((*layout & ~kKnownLayoutBits) != 0 ||
            (*layout & static_cast<uint64_t>(Rendering::VertexAttributeFlags::HasPosition)) == 0)
        {
            error = "mesh layout line '" + std::string(line) +
                    "' names a layout without a position or with a flag no vertex stream has. Export again: the "
                    "export writes this file before each cook.";
            return {};
        }
        pairs.push_back({std::string(line.substr(tab + 1)), static_cast<Rendering::VertexAttributeFlags>(*layout)});
    }
    return pairs;
}
} // namespace

std::vector<Rendering::VertexAttributeFlags> ShippedExtraMeshLayouts(const std::vector<ShippedMeshDraw>& draws)
{
    std::vector<Rendering::VertexAttributeFlags> layouts;
    for (const ShippedMeshDraw& draw : draws)
    {
        if (draw.MeshLayout != Rendering::VertexAttributeFlags::None && !IsPrewarmMeshLayout(draw.MeshLayout))
            layouts.push_back(draw.MeshLayout);
    }
    std::ranges::sort(layouts);
    layouts.erase(std::unique(layouts.begin(), layouts.end()), layouts.end());
    return layouts;
}

std::vector<MeshLayoutPair> ShippedMeshLayoutPairs(const std::vector<ShippedMeshDraw>& draws,
                                                   const std::vector<MeshLayoutMaterial>& alwaysShipped)
{
    std::vector<MeshLayoutPair> pairs;
    for (const ShippedMeshDraw& draw : draws)
    {
        if (draw.MeshLayout != Rendering::VertexAttributeFlags::None)
            AddExtraPair(pairs, draw.Material, draw.MeshLayout);
    }
    const std::vector<Rendering::VertexAttributeFlags> unionLayouts = ShippedExtraMeshLayouts(draws);
    for (const MeshLayoutMaterial& material : alwaysShipped)
    {
        for (const Rendering::VertexAttributeFlags layout : unionLayouts)
            AddExtraPair(pairs, material, layout);
    }
    std::ranges::sort(pairs);
    pairs.erase(std::unique(pairs.begin(), pairs.end()), pairs.end());
    return pairs;
}

bool WriteMeshLayoutPairs(const std::filesystem::path& path, const std::vector<MeshLayoutPair>& pairs,
                          std::string& error)
{
    if (!PublishTextFile(path, FormatMeshLayoutPairs(pairs)))
    {
        error = "Could not write the mesh layouts for the material cook to '" + PathToUtf8(path) +
                "'. Free disk space or make the folder writable, then export again.";
        return false;
    }
    return true;
}

std::vector<MeshLayoutPair> ReadMeshLayoutPairsFile(const std::filesystem::path& path, std::string& error)
{
    error.clear();
    String text;
    if (!ReadFileTextShared(path, text))
    {
        error = "Could not read the mesh layouts for the material cook from '" + PathToUtf8(path) +
                "'. Export again: the export writes this file before each cook.";
        return {};
    }
    std::vector<MeshLayoutPair> pairs = ParseMeshLayoutPairs(text, error);
    if (!error.empty())
        error = "'" + PathToUtf8(path) + "': " + error;
    return pairs;
}

bool WriteMaterialCookTextures(const std::filesystem::path& path, std::span<const MaterialCookTexture> textures,
                               std::string& error)
{
    std::string text;
    for (const MaterialCookTexture& texture : textures)
        text += texture.Guid + '\t' + PathToUtf8(texture.Path) + '\n';
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
    if (out)
        return true;
    error = "Could not write the textures for the material cook to '" + PathToUtf8(path) +
            "'. Check that the build folder is writable.";
    return false;
}

std::vector<MaterialCookTexture> ReadMaterialCookTexturesFile(const std::filesystem::path& path, std::string& error)
{
    error.clear();
    String text;
    if (!ReadFileTextShared(path, text))
    {
        error = "Could not read the textures for the material cook from '" + PathToUtf8(path) +
                "'. Export again: the export writes this file before each cook.";
        return {};
    }
    std::vector<MaterialCookTexture> textures;
    std::size_t lineNumber = 0;
    for (std::string_view rest = text; !rest.empty();)
    {
        const std::size_t end = rest.find('\n');
        const std::string_view line = rest.substr(0, end);
        rest = end == std::string_view::npos ? std::string_view{} : rest.substr(end + 1);
        ++lineNumber;
        const std::size_t tab = line.find('\t');
        if (tab == std::string_view::npos || tab == 0 || tab + 1 == line.size())
        {
            error = "'" + PathToUtf8(path) + "' line " + std::to_string(lineNumber) +
                    ": expected \"<guid>\\t<path>\". Export again: the export writes this file before each cook.";
            return {};
        }
        textures.push_back({std::string(line.substr(0, tab)), PathFromUtf8(line.substr(tab + 1))});
    }
    return textures;
}

} // namespace GameEngine
