#include "Engine/Build/MaterialVariantCookTool.h"
#include "ShippedMeshLayoutPairs.h"

#include "AssetCore/PathNormalization.h"
#include "Assets/AssetRegistry.h"
#include "Core/ApplicationPaths.h"
#include "Engine/Rendering/MaterialPrewarmVariants.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/PackageShaderDirs.h"
#include "Engine/Rendering/Pipeline/Nodes/WorldRenderNode.h"
#include "Rendering/Geometry/VertexAttributeFlags.h"
#include "Rendering/Materials/MaterialAlphaMode.h"
#include "Rendering/Materials/MaterialKeywordDerivation.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "Rendering/ShaderCache/ShaderProgramIndex.h"
#include "Types/FlatSet.h"
#include "Types/ParseNumber.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"
#include "Types/Types.h"

#include <nlohmann/json.hpp>

#include <algorithm>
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
    const bool ddgiVolume = components.contains("DDGIVolume");
    Rendering::WorldPassViewReach effects;
    effects.AmbientOcclusion = components.contains("AmbientOcclusionEffect");
    effects.HeightFog = components.contains("HeightFogEffect") && HasPass(passes, "HeightFogParamsUpload");
    // A DDGI volume keeps a shading-normal history, which writes the reflection slices too.
    effects.Reflections = components.contains("ScreenSpaceReflectionsEffect") || ddgiVolume;
    effects.DDGI = ddgiVolume && HasPass(passes, "DDGIGen");
    // The ocean's graph node captures the mirror of each view with water (OceanRenderNode).
    effects.PlanarReflectionPass = components.contains("OceanSurface") && HasPass(passes, "OceanRender");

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

// The materials of `failures` with failed variants, in record order, each once with its failed variants:
// `<material>: <variant>, <variant>`.
std::vector<std::string> FailedCookMaterials(const std::vector<MaterialCookFailure>& failures)
{
    std::vector<std::string> materials;
    std::vector<std::vector<std::string>> variants;
    for (const MaterialCookFailure& failure : failures)
    {
        if (failure.Variant.empty())
            continue;
        const auto found = std::ranges::find(materials, failure.Material);
        if (found == materials.end())
        {
            materials.push_back(failure.Material);
            variants.push_back({failure.Variant});
            continue;
        }
        std::vector<std::string>& list = variants[static_cast<std::size_t>(found - materials.begin())];
        if (std::ranges::find(list, failure.Variant) == list.end())
            list.push_back(failure.Variant);
    }
    for (std::size_t i = 0; i < materials.size(); ++i)
        materials[i] += ": " + Join(variants[i], ", ");
    return materials;
}

// Appends `lines` to `message`, one indented line each: at most 20, then the count of the rest.
void AppendListedMaterials(std::string& message, const std::vector<std::string>& lines)
{
    constexpr std::size_t kListedMaterials = 20;
    for (std::size_t i = 0; i < lines.size() && i < kListedMaterials; ++i)
        message += "\n  " + lines[i];
    if (lines.size() > kListedMaterials)
        message += "\n  and " + std::to_string(lines.size() - kListedMaterials) + " more";
}

// The warning of a cook that exited `exitCode` != 0: the failed materials of its record, grouped and
// capped, else what ships and the cook's last output.
std::string DescribeFailedCook(int exitCode, const std::optional<MaterialCookRecord>& record,
                               std::string_view outputTail)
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
        AppendListedMaterials(message, unloaded);
    }
    if (!failed.empty())
    {
        message += unloaded.empty() ? "; these" : "\nThese";
        message += " materials compile when the game first draws them:";
        AppendListedMaterials(message, failed);
    }
    return message;
}

// Writes `text` to `path` through a temporary sibling, so a reader never sees a part of it.
bool PublishTextFile(const std::filesystem::path& path, const std::string& text)
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    const std::filesystem::path temp = FileSystem::MakeTemporarySiblingPath(path);
    bool written = false;
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        written = static_cast<bool>(out.write(text.data(), static_cast<std::streamsize>(text.size())).flush());
    }
    if (!written)
        std::filesystem::remove(temp, ec);
    return written && FileSystem::PublishFile(temp, path);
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
        else
            return std::nullopt;
    }
    return record;
}

void RemoveMaterialCookOutputs(const std::filesystem::path& cookCache)
{
    std::error_code ec;
    std::filesystem::remove(cookCache / kMaterialCookRecordFileName, ec);
    std::filesystem::remove(cookCache / Rendering::kShaderProgramIndexFileName, ec);
    FileSystem::RemoveOrphanedTemporaryFiles(cookCache, kMaterialCookRecordFileName);
}

MaterialCookOutcome ReadMaterialCookOutcome(const std::filesystem::path& cookCache, int exitCode,
                                            std::string_view outputTail)
{
    MaterialCookOutcome outcome;
    outcome.Record = ReadMaterialCookRecord(cookCache);
    if (exitCode != 0)
    {
        outcome.Warning = DescribeFailedCook(exitCode, outcome.Record, outputTail);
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

} // namespace GameEngine
