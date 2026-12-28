#include "Rendering/Materials/Shader/ShaderMetaJson.h"
#include "Rendering/Materials/Shader/ShaderMetaValidation.h"
#include "Rendering/Materials/Shader/ShaderReflection.h"
#include "Rendering/ShaderCache/ShaderMetaBinary.h"
#include "Rendering/ShaderCache/ShaderPackageContainer.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{

using GameEngine::EndsWithIgnoreCase;
using GameEngine::PathFromUtf8;
using GameEngine::PathToNativeUtf8;
using namespace GameEngine::Rendering;

#if RENDERING_ENABLE_SPIRV_REFLECTION

bool ReadFileWords(const std::filesystem::path& path, std::vector<uint32_t>& out)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    std::vector<char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (bytes.size() % 4 != 0)
        return false;
    out.resize(bytes.size() / 4);
    if (!bytes.empty())
        std::memcpy(out.data(), bytes.data(), bytes.size());
    return true;
}

bool ReadFileBytes(const std::filesystem::path& path, std::vector<uint8_t>& out)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

bool WriteFileBytes(const std::filesystem::path& path, std::span<const uint8_t> bytes)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out)
        return false;
    if (!bytes.empty())
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return out.good();
}

bool WriteShaderPkg(const std::filesystem::path& outPath,
                    const ShaderMeta& meta,
                    const std::vector<std::pair<std::string, std::vector<uint32_t>>>& stages)
{
    std::vector<uint8_t> metaBytes;
    std::string error;
    if (!EncodeShaderMetaBinary(meta, metaBytes, &error))
    {
        std::cerr << error << "\n";
        return false;
    }
    std::vector<ShaderPackageChunkSource> chunks;
    chunks.push_back({std::string(kShaderPackageMetaChunk), metaBytes});
    for (const auto& [key, words] : stages)
    {
        chunks.push_back({key + std::string(kShaderPackageSpirvSuffix),
                          std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(words.data()),
                                                   words.size() * sizeof(uint32_t))});
    }
    std::vector<uint8_t> container;
    if (!WriteShaderPackageContainer(chunks, container, &error))
    {
        std::cerr << error << "\n";
        return false;
    }
    return WriteFileBytes(outPath, container);
}

// A package read whole, with its validated chunk table pointing into `Bytes`.
struct LoadedPackage
{
    std::vector<uint8_t> Bytes;
    std::vector<ShaderPackageChunkView> Chunks;
};

bool LoadPackage(const std::filesystem::path& path, LoadedPackage& out)
{
    if (!ReadFileBytes(path, out.Bytes))
    {
        std::cerr << "Failed to open package: " << PathToNativeUtf8(path) << "\n";
        return false;
    }
    std::string error;
    if (ReadShaderPackageContainer(out.Bytes, out.Chunks, &error) != ShaderPackageReadResult::Read)
    {
        std::cerr << PathToNativeUtf8(path) << ": " << error << "\n";
        return false;
    }
    return true;
}

const ShaderPackageChunkView* FindChunk(const LoadedPackage& pkg, std::string_view name)
{
    for (const ShaderPackageChunkView& chunk : pkg.Chunks)
    {
        if (chunk.Name == name)
            return &chunk;
    }
    return nullptr;
}

// `--chunk NAME=PATH`: the chunk a read or append mode acts on, and the file
// that holds (append) or receives (read) its bytes.
struct ChunkFileArgument
{
    std::string Name;
    std::filesystem::path Path;
};

bool ParseChunkFileArgument(std::string_view text, ChunkFileArgument& out)
{
    const std::size_t separator = text.find('=');
    if (separator == std::string_view::npos || separator == 0 || separator + 1 == text.size())
        return false;
    out.Name = std::string(text.substr(0, separator));
    out.Path = PathFromUtf8(text.substr(separator + 1));
    return true;
}

// Print the package's meta as JSON. The package stores it as binary; JSON is
// this tool's output format, not the package's storage format.
int InspectPackage(const std::filesystem::path& path)
{
    LoadedPackage pkg;
    if (!LoadPackage(path, pkg))
        return 6;
    const ShaderPackageChunkView* meta = FindChunk(pkg, kShaderPackageMetaChunk);
    if (!meta)
    {
        std::cerr << "No meta-bin in package\n";
        return 6;
    }
    ShaderMeta inspected{};
    std::string metaErr;
    if (!DecodeShaderMetaBinary(meta->Bytes.data(), meta->Bytes.size(), inspected, &metaErr))
    {
        std::cerr << "Failed to decode meta-bin: " << metaErr << "\n";
        return 6;
    }
    std::cout << nlohmann::json(inspected).dump() << std::endl;
    return 0;
}

// Print the chunk table as JSON, in file order: [{"name", "type", "size"}, ...].
int ListPackageChunks(const std::filesystem::path& path)
{
    LoadedPackage pkg;
    if (!LoadPackage(path, pkg))
        return 6;
    nlohmann::json listing = nlohmann::json::array();
    for (const ShaderPackageChunkView& chunk : pkg.Chunks)
        listing.push_back({{"name", chunk.Name}, {"type", chunk.Type}, {"size", chunk.Bytes.size()}});
    std::cout << listing.dump() << std::endl;
    return 0;
}

int ReadPackageChunks(const std::filesystem::path& path, const std::vector<ChunkFileArgument>& requests)
{
    LoadedPackage pkg;
    if (!LoadPackage(path, pkg))
        return 6;
    for (const ChunkFileArgument& request : requests)
    {
        const ShaderPackageChunkView* chunk = FindChunk(pkg, request.Name);
        if (!chunk)
        {
            std::cerr << PathToNativeUtf8(path) << ": no chunk named '" << request.Name << "'\n";
            return 6;
        }
        if (!WriteFileBytes(request.Path, chunk->Bytes))
        {
            std::cerr << "Failed to write " << PathToNativeUtf8(request.Path) << "\n";
            return 5;
        }
    }
    return 0;
}

// Rewrite the package with the given chunks after its existing ones.
int AppendPackageChunks(const std::filesystem::path& path, const std::vector<ChunkFileArgument>& additions)
{
    LoadedPackage pkg;
    if (!LoadPackage(path, pkg))
        return 6;
    std::vector<std::vector<uint8_t>> addedBytes(additions.size());
    std::vector<ShaderPackageChunkSource> chunks;
    for (const ShaderPackageChunkView& chunk : pkg.Chunks)
        chunks.push_back({chunk.Name, chunk.Bytes});
    for (std::size_t i = 0; i < additions.size(); ++i)
    {
        if (!ReadFileBytes(additions[i].Path, addedBytes[i]))
        {
            std::cerr << "Failed to read " << PathToNativeUtf8(additions[i].Path) << "\n";
            return 7;
        }
        chunks.push_back({additions[i].Name, addedBytes[i]});
    }
    std::vector<uint8_t> container;
    std::string error;
    if (!WriteShaderPackageContainer(chunks, container, &error))
    {
        std::cerr << PathToNativeUtf8(path) << ": " << error << "\n";
        return 5;
    }
    if (!WriteFileBytes(path, container))
    {
        std::cerr << "Failed to write " << PathToNativeUtf8(path) << "\n";
        return 5;
    }
    return 0;
}

// Rewrites each package without the SPIR-V of every stage that also carries WGSL: a browser
// reads only the WGSL (ShaderPackageIO serves a stage's WGSL in place of its SPIR-V), so a
// package shipped to one keeps SPIR-V only for a stage the cook gave no WGSL.
int StripSpirvWithWgsl(const std::vector<std::filesystem::path>& paths)
{
    for (const std::filesystem::path& path : paths)
    {
        LoadedPackage pkg;
        if (!LoadPackage(path, pkg))
            return 6;
        std::vector<std::string> wgslStages;
        for (const ShaderPackageChunkView& chunk : pkg.Chunks)
        {
            if (chunk.Name.ends_with(kShaderPackageWgslSuffix))
                wgslStages.push_back(chunk.Name.substr(0, chunk.Name.size() - kShaderPackageWgslSuffix.size()));
        }
        std::vector<ShaderPackageChunkSource> chunks;
        for (const ShaderPackageChunkView& chunk : pkg.Chunks)
        {
            const bool spirvWithWgsl = chunk.Name.ends_with(kShaderPackageSpirvSuffix) &&
                std::find(wgslStages.begin(), wgslStages.end(),
                          chunk.Name.substr(0, chunk.Name.size() - kShaderPackageSpirvSuffix.size())) != wgslStages.end();
            if (!spirvWithWgsl)
                chunks.push_back({chunk.Name, chunk.Bytes});
        }
        if (chunks.size() == pkg.Chunks.size())
            continue;
        std::vector<uint8_t> container;
        std::string error;
        if (!WriteShaderPackageContainer(chunks, container, &error))
        {
            std::cerr << PathToNativeUtf8(path) << ": " << error << "\n";
            return 5;
        }
        if (!WriteFileBytes(path, container))
        {
            std::cerr << "Failed to write " << PathToNativeUtf8(path) << "\n";
            return 5;
        }
    }
    return 0;
}

bool LoadRecipe(const std::filesystem::path& path, nlohmann::json& out)
{
    std::ifstream rin(path, std::ios::binary);
    if (!rin)
    {
        std::cerr << "Failed to open recipe: " << PathToNativeUtf8(path) << "\n";
        return false;
    }
    try
    {
        out = nlohmann::json::parse(rin);
    }
    catch (const nlohmann::json::parse_error& e)
    {
        std::cerr << "Failed to parse recipe: " << PathToNativeUtf8(path) << " (byte " << e.byte << "): " << e.what()
                  << "\n";
        return false;
    }
    catch (const nlohmann::json::exception& e)
    {
        std::cerr << "Failed to parse recipe: " << PathToNativeUtf8(path) << ": " << e.what() << "\n";
        return false;
    }
    if (!out.is_object())
    {
        std::cerr << "Failed to parse recipe: " << PathToNativeUtf8(path) << ": expected a JSON object\n";
        return false;
    }
    return true;
}

bool ReadRecipePath(const nlohmann::json& recipe,
                    const std::filesystem::path& recipePath,
                    const char* key,
                    std::filesystem::path& target)
{
    const auto it = recipe.find(key);
    if (it == recipe.end())
        return true;
    if (!it->is_string())
    {
        std::cerr << "Invalid recipe: " << PathToNativeUtf8(recipePath) << ": field '" << key
                  << "' must be a string, got " << it->type_name() << "\n";
        return false;
    }
    if (target.empty())
        target = PathFromUtf8(it->get_ref<const std::string&>());
    return true;
}

void PrintUsage()
{
    std::cout
        << "Usage:\n"
           "  ShaderReflect [--vs path] [--fs path] [--cs path] [--ms path] [--gs path]\n"
           "                [--out out.json|out.shaderpkg] [--recipe recipe.json]\n"
           "  ShaderReflect --inspect file.shaderpkg\n"
           "  ShaderReflect --list-chunks file.shaderpkg\n"
           "  ShaderReflect --read-chunk file.shaderpkg --chunk NAME=PATH [--chunk NAME=PATH ...]\n"
           "  ShaderReflect --append-chunk file.shaderpkg --chunk NAME=PATH [--chunk NAME=PATH ...]\n"
           "  ShaderReflect --strip-spirv-with-wgsl file.shaderpkg [file.shaderpkg ...]\n"
           "  ShaderReflect --help\n"
           "\n"
           "Options:\n"
           "  --vs, --fs, --cs, --ms, --gs <path>  SPIR-V input for vertex, fragment, compute, mesh, or geometry stage\n"
           "  --out <path>                         Write .shaderpkg (if ending in .shaderpkg) or JSON; omit for stdout\n"
           "  --recipe <path>                      JSON object with optional string fields vs, fs, cs, ms, gs, out (CLI overrides)\n"
           "  --inspect <file.shaderpkg>           Print decoded reflection metadata as JSON\n"
           "  --list-chunks <file.shaderpkg>       Print the package chunk table as JSON\n"
           "  --read-chunk <file.shaderpkg>        Extract chunks named by --chunk NAME=PATH\n"
           "  --append-chunk <file.shaderpkg>      Append chunks named by --chunk NAME=PATH in place\n"
           "  --chunk <NAME=PATH>                  Chunk name and file path for --read-chunk or --append-chunk\n"
           "  --strip-spirv-with-wgsl <file...>    Remove stage SPIR-V chunks that also have WGSL chunks in place\n"
           "  --help                               Print this usage and exit\n"
           "\n"
           "Exit codes:\n"
           "  0  Success\n"
           "  1  Malformed --chunk, --read-chunk or --append-chunk without --chunk, or no input stages\n"
           "  2  Reflection disabled at build time (RENDERING_ENABLE_SPIRV_REFLECTION=OFF)\n"
           "  3  Failed to read a SPIR-V input file\n"
           "  4  SPIR-V reflection failed\n"
           "  5  Failed to encode or write an output file or package\n"
           "  6  Failed to open, decode, or read a chunk from a .shaderpkg package\n"
           "  7  Failed to open, parse, or validate a --recipe file, or failed to read a --chunk input file\n"
           "  8  Merged shader metadata failed validation\n";
}

int ReflectStage(const std::filesystem::path& path,
                 ShaderStageKind stageKind,
                 const char* key,
                 const ReflectionOptions& opts,
                 std::vector<StageReflectionResult>& results,
                 std::vector<std::pair<std::string, std::vector<uint32_t>>>& stageBytes)
{
    if (path.empty())
        return 0;
    std::vector<uint32_t> words;
    if (!ReadFileWords(path, words))
    {
        std::cerr << "Failed to read SPIR-V: " << PathToNativeUtf8(path) << "\n";
        return 3;
    }
    StageReflectionResult reflected{};
    std::string err;
    if (!ReflectSpirv(stageKind, words.data(), words.size(), opts, reflected, &err))
    {
        std::cerr << "ReflectSpirv failed: " << err << "\n";
        return 4;
    }
    results.push_back(std::move(reflected));
    stageBytes.emplace_back(key, std::move(words));
    return 0;
}

#endif

int RunShaderReflect([[maybe_unused]] std::span<const std::string> args)
{
#if !RENDERING_ENABLE_SPIRV_REFLECTION
    std::cerr << "Reflection is disabled at build time (RENDERING_ENABLE_SPIRV_REFLECTION=OFF)\n";
    return 2;
#else
    std::filesystem::path vs, fs, cs, ms, gs, outPath, recipePath, inspectPath, listPath, readPath, appendPath;
    std::vector<ChunkFileArgument> chunkArguments;
    std::vector<std::filesystem::path> stripPaths;
    for (std::size_t i = 0; i < args.size(); ++i)
    {
        const std::string_view a = args[i];
        if (a == "--vs" && i + 1 < args.size())
            vs = PathFromUtf8(args[++i]);
        else if (a == "--fs" && i + 1 < args.size())
            fs = PathFromUtf8(args[++i]);
        else if (a == "--cs" && i + 1 < args.size())
            cs = PathFromUtf8(args[++i]);
        else if (a == "--ms" && i + 1 < args.size())
            ms = PathFromUtf8(args[++i]);
        else if (a == "--gs" && i + 1 < args.size())
            gs = PathFromUtf8(args[++i]);
        else if (a == "--out" && i + 1 < args.size())
            outPath = PathFromUtf8(args[++i]);
        else if (a == "--recipe" && i + 1 < args.size())
            recipePath = PathFromUtf8(args[++i]);
        else if (a == "--inspect" && i + 1 < args.size())
            inspectPath = PathFromUtf8(args[++i]);
        else if (a == "--list-chunks" && i + 1 < args.size())
            listPath = PathFromUtf8(args[++i]);
        else if (a == "--read-chunk" && i + 1 < args.size())
            readPath = PathFromUtf8(args[++i]);
        else if (a == "--append-chunk" && i + 1 < args.size())
            appendPath = PathFromUtf8(args[++i]);
        else if (a == "--strip-spirv-with-wgsl")
        {
            for (++i; i < args.size(); ++i)
                stripPaths.push_back(PathFromUtf8(args[i]));
        }
        else if (a == "--chunk" && i + 1 < args.size())
        {
            const std::string& raw = args[++i];
            ChunkFileArgument chunk;
            if (!ParseChunkFileArgument(raw, chunk))
            {
                std::cerr << "--chunk expects NAME=PATH, got '" << raw << "'\n";
                return 1;
            }
            chunkArguments.push_back(std::move(chunk));
        }
        else if (a == "--help")
        {
            PrintUsage();
            return 0;
        }
    }

    if (!inspectPath.empty())
        return InspectPackage(inspectPath);
    if (!listPath.empty())
        return ListPackageChunks(listPath);
    if (!stripPaths.empty())
        return StripSpirvWithWgsl(stripPaths);
    if ((!readPath.empty() || !appendPath.empty()) && chunkArguments.empty())
    {
        std::cerr << "--read-chunk and --append-chunk need at least one --chunk NAME=PATH\n";
        return 1;
    }
    if (!readPath.empty())
        return ReadPackageChunks(readPath, chunkArguments);
    if (!appendPath.empty())
        return AppendPackageChunks(appendPath, chunkArguments);

    // Recipe mode: populate stages and output path from JSON recipe
    if (!recipePath.empty())
    {
        nlohmann::json rj;
        if (!LoadRecipe(recipePath, rj))
            return 7;
        struct RecipeField
        {
            const char* Key;
            std::filesystem::path* Target;
        };
        const std::array<RecipeField, 6> recipeFields = {{
            {"vs", &vs},
            {"fs", &fs},
            {"cs", &cs},
            {"ms", &ms},
            {"gs", &gs},
            {"out", &outPath},
        }};
        for (const RecipeField& field : recipeFields)
        {
            if (!ReadRecipePath(rj, recipePath, field.Key, *field.Target))
                return 7;
        }
    }

    if (vs.empty() && fs.empty() && cs.empty() && ms.empty() && gs.empty())
    {
        std::cerr << "No inputs provided. Use --help for usage.\n";
        return 1;
    }

    std::vector<StageReflectionResult> results;
    ReflectionOptions opts{};
    std::vector<std::pair<std::string, std::vector<uint32_t>>> stageBytes;

    struct StageInput
    {
        const std::filesystem::path* Path;
        ShaderStageKind Kind;
        const char* Key;
    };
    const std::array<StageInput, 5> stageInputs = {{
        {&vs, ShaderStageKind::Vertex, "vs"},
        {&fs, ShaderStageKind::Fragment, "fs"},
        {&cs, ShaderStageKind::Compute, "cs"},
        {&ms, ShaderStageKind::Mesh, "ms"},
        {&gs, ShaderStageKind::Geometry, "gs"},
    }};
    for (const StageInput& stage : stageInputs)
    {
        if (const int status = ReflectStage(*stage.Path, stage.Kind, stage.Key, opts, results, stageBytes); status != 0)
            return status;
    }

    ShaderMeta meta = MergeStages(results);

    // Validate and fail-fast on errors
    {
        auto report = ValidateShaderMeta(meta, 128);
        if (report.HasErrors())
        {
            for (const auto& issue : report.Issues)
            {
                if (issue.Severity == IssueSeverity::Error)
                    std::cerr << "Validation error [" << issue.Code << "]: " << issue.Message << "\n";
            }
            return 8; // validation error code
        }
    }

    // Output selection
    const nlohmann::json metaJson = meta;
    if (outPath.empty())
    {
        std::cout << metaJson.dump() << std::endl;
    }
    else if (EndsWithIgnoreCase(PathToNativeUtf8(outPath), ".shaderpkg"))
    {
        if (!WriteShaderPkg(outPath, meta, stageBytes))
        {
            std::cerr << "Failed to write .shaderpkg: " << PathToNativeUtf8(outPath) << "\n";
            return 5;
        }
    }
    else
    {
        const std::string dumped = metaJson.dump();
        const std::span<const uint8_t> dumpedBytes(reinterpret_cast<const uint8_t*>(dumped.data()), dumped.size());
        if (!WriteFileBytes(outPath, dumpedBytes))
        {
            std::cerr << "Failed to write output file: " << PathToNativeUtf8(outPath) << "\n";
            return 5;
        }
    }
    return 0;
#endif
}

} // namespace

// RunShaderReflect takes the arguments as UTF-8. The narrow arguments of a main are UTF-8 only from Windows 10
// version 1903 on (cmake/Utf8CodePage.cmake), so the wide arguments are converted instead.
#if defined(_WIN32)
int wmain(int argc, wchar_t** argv)
{
    const std::vector<std::string> args = GameEngine::Utf8Arguments(argc, argv);
    return RunShaderReflect(args);
}
#else
int main(int argc, char** argv)
{
    std::vector<std::string> args;
    if (argc > 1)
    {
        args.reserve(static_cast<std::size_t>(argc - 1));
        for (int i = 1; i < argc; ++i)
            args.emplace_back(argv[i]);
    }
    return RunShaderReflect(args);
}
#endif
