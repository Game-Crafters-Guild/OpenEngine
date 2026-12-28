#include "Rendering/Materials/Shader/ShaderCompileService.h"

#include "Logger/Logger.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/FramePipelineWork.h"
#include "Rendering/Common/Utils.h"
#include "Types/FlatMap.h"
#include "Types/FormatNumber.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"
#include "Rendering/Materials/Shader/ShaderMetaValidation.h"
#include "Rendering/Materials/Shader/ShaderReflection.h"
#include "../../ShaderCache/ShaderCacheArchivePrivate.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "ShaderIncludeClosure.h"
#include "ShaderSourceCache.h"
#include "../SlangCompileLane.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <optional>
#include <ranges>
#include <string_view>

#if defined(RENDERING_HAS_SHADERC) && RENDERING_HAS_SHADERC
#include <shaderc/shaderc.hpp>
#endif

namespace GameEngine { namespace Rendering {

namespace {
static std::atomic<uint64_t> g_TotalCompilations{0};
// Highest SPIR-V version the active backend can consume (see SetMaxSupportedSpirv).
// Defaults to 1.5 so that, absent a backend, shaders compile to the widely-loadable
// target.
static std::atomic<ShaderCompileService::SpirvTarget> g_MaxBackendSpirv{
    ShaderCompileService::SpirvTarget::Spirv_1_5};
// Whether this process may compile shader source. A shaderc-less build can
// never turn it on; a build that has shaderc may turn it OFF to run exactly as
// a cook-only runtime does (see SetCompilerAvailable).
static std::atomic<bool> g_CompilerAvailable{
#if defined(RENDERING_HAS_SHADERC) && RENDERING_HAS_SHADERC
    true
#else
    false
#endif
};

#if defined(RENDERING_HAS_SHADERC) && RENDERING_HAS_SHADERC
// Only the current synchronous job can borrow this stack-owned compiler. Restore
// the previous job if the pool runs another prewarm inline or the build throws.
struct CompilerBatch
{
    CompilerBatch() : Previous(Current) { Current = this; }
    ~CompilerBatch() { Current = Previous; }

    CompilerBatch(const CompilerBatch&) = delete;
    CompilerBatch& operator=(const CompilerBatch&) = delete;

    static inline thread_local CompilerBatch* Current = nullptr;
    CompilerBatch* Previous;
    std::optional<shaderc::Compiler> Compiler;
};
#endif
} // namespace

void ShaderCompileService::RunCompileBatch(FunctionRef<void()> work)
{
#if defined(RENDERING_HAS_SHADERC) && RENDERING_HAS_SHADERC
    CompilerBatch batch;
#endif
    work();
}

bool ShaderCompileService::IsCompilerAvailable()
{
    return g_CompilerAvailable.load(std::memory_order_relaxed);
}

void ShaderCompileService::SetCompilerAvailable(bool available)
{
#if defined(RENDERING_HAS_SHADERC) && RENDERING_HAS_SHADERC
    g_CompilerAvailable.store(available, std::memory_order_relaxed);
#else
    (void)available;
#endif
}

uint64_t ShaderCompileService::GetTotalCompilations()
{
    return g_TotalCompilations.load(std::memory_order_relaxed);
}

bool ShaderCompileService::IsSlangLaneEnabled()
{
    return SlangLane::Enabled();
}

void ShaderCompileService::SetMaxSupportedSpirv(SpirvTarget target)
{
    g_MaxBackendSpirv.store(target, std::memory_order_relaxed);
}

ShaderCompileService::SpirvTarget ShaderCompileService::MaxSupportedSpirv()
{
    return g_MaxBackendSpirv.load(std::memory_order_relaxed);
}

std::string_view ShaderCompileService::CacheKeyTarget()
{
    // The version stands for everything the engine itself writes into a package that the key's
    // inputs cannot see (the key format, the embedded compiler, the reflection walker's output), so
    // it is bumped whenever any of those changes, and the entries an older engine wrote are
    // orphaned rather than migrated: never addressed again.
    // v8: reflection preserves unsigned sampled-image types for WebGPU layouts.
    return MaxSupportedSpirv() == SpirvTarget::Spirv_1_6
        ? "ShaderCompileServiceTarget:v8:backend-max=spv1.6;mesh-floor=spv1.6"
        : "ShaderCompileServiceTarget:v8:backend-max=spv1.5;mesh-floor=spv1.6";
}

namespace {

// A program key is the 64-bit content hash as 16 lower-case hex digits. It names the cache folder.
constexpr int kProgramKeyDigits = 16;

// Resolve a stage's source text: the in-memory inlineSource when present, else read srcPath.
static bool ResolveStageSource(const ShaderStageCompileSpec& spec,
                               const std::filesystem::path& srcPath,
                               std::string& out, std::string* outError)
{
    if (!spec.inlineSource.empty())
    {
        out = spec.inlineSource;
        return true;
    }
    const ShaderSourceCache::EntryPtr entry =
        ShaderSourceCache::Get().Read(srcPath, ShaderSourceCache::NormalizedKey(srcPath));
    if (!entry)
    {
        if (outError)
            *outError = "Failed to open file: " + PathToUtf8(srcPath);
        return false;
    }
    out = entry->Bytes;
    return true;
}

static bool IsHlslPath(const std::filesystem::path& p)
{
    const std::string extension = LowerCaseExtension(p);
    return extension == ".hlsl";
}

static bool IsGlslPath(const std::filesystem::path& p)
{
    const std::string extension = LowerCaseExtension(p);
    return extension == ".glsl" || extension == ".vert" || extension == ".frag" || extension == ".comp" ||
           extension == ".geom";
}

// Dev-flag Slang lane (see SlangCompileLane.h): .slang stages compile via an
// external slangc and are rejected loudly unless GE_SHADER_SLANG_LANE is set.
static bool IsSlangPath(const std::filesystem::path& p)
{
    const std::string extension = LowerCaseExtension(p);
    return extension == ".slang";
}

static bool MapStage(const std::string& stageLower, ShaderStageKind& outStage, std::string& outErr)
{
    if (stageLower == "vs") { outStage = ShaderStageKind::Vertex; return true; }
    if (stageLower == "fs") { outStage = ShaderStageKind::Fragment; return true; }
    if (stageLower == "cs") { outStage = ShaderStageKind::Compute; return true; }
    if (stageLower == "gs") { outStage = ShaderStageKind::Geometry; return true; }
    if (stageLower == "ms") { outStage = ShaderStageKind::Mesh; return true; }
    outErr = "Unsupported stage key: " + stageLower;
    return false;
}

#if defined(RENDERING_HAS_SHADERC) && RENDERING_HAS_SHADERC

// The place in `dir` that the include search reads for `operand`, as UTF-8 text. An operand that is not valid UTF-8
// names no file, so the text is the folder alone.
static std::string SearchedIncludePath(const std::filesystem::path& dir,
                                       const std::optional<std::filesystem::path>& operand)
{
    return PathToUtf8(operand ? dir / *operand : dir);
}

class FileIncluder final : public shaderc::CompileOptions::IncluderInterface
{
public:
    explicit FileIncluder(std::vector<std::filesystem::path> dirs,
                          FlatMap<std::string, uint64_t>* outIncludeHashes)
        : m_Dirs(std::move(dirs))
        , m_DirsSignature(ShaderSourceCache::MakeRootsSignature(m_Dirs))
        , m_OutIncludeHashes(outIncludeHashes)
    {
    }

    shaderc_include_result* GetInclude(const char* requested_source,
                                       shaderc_include_type /*type*/,
                                       const char* requesting_source,
                                       size_t /*include_depth*/) override
    {
        auto* result = new shaderc_include_result();
        const std::string operand(requested_source ? requested_source : "");
        const std::filesystem::path requestingDir =
            requesting_source && requesting_source[0] ? PathFromUtf8(requesting_source).parent_path()
                                                      : std::filesystem::path{};

        // The same resolution and the same bytes the key's closure walk folded
        // (CollectIncludeClosure), so the program compiled here is the one its key names.
        ShaderSourceCache& cache = ShaderSourceCache::Get();
        std::string refusal;
        const ShaderSourceCache::ResolutionPtr resolved =
            cache.ResolveInclude(requestingDir, m_Dirs, m_DirsSignature, operand, &refusal);
        if (!refusal.empty())
        {
            // shaderc reads an empty source name as a failed include, and the content as its message.
            m_OwnedStrings.emplace_back("'" + std::string(requesting_source ? requesting_source : "<root>") +
                                        "' names " + refusal);
            const std::string& message = m_OwnedStrings.back();
            result->source_name = "";
            result->source_name_length = 0;
            result->content = message.c_str();
            result->content_length = message.size();
            result->user_data = nullptr;
            return result;
        }
        const ShaderSourceCache::EntryPtr entry = resolved ? cache.Read(resolved->Candidate, resolved->Key) : nullptr;
        if (entry)
        {
            if (m_OutIncludeHashes && !m_OutIncludeHashes->Contains(resolved->Key))
                m_OutIncludeHashes->InsertOrAssign(resolved->Key, entry->Hash);

            m_OwnedStrings.emplace_back(PathToUtf8(resolved->Candidate));
            m_OwnedEntries.push_back(entry);
            const std::string& resolvedName = m_OwnedStrings.back();

            result->source_name = resolvedName.c_str();
            result->source_name_length = resolvedName.size();
            result->content = entry->Bytes.c_str();
            result->content_length = entry->Bytes.size();
            result->user_data = nullptr;
            return result;
        }

        // shaderc reads an empty result as an include that succeeded, so a missing file drops its
        // contents with no error. Log every include that the search cannot find.
        {
            const std::optional<std::filesystem::path> operandPath = PathFromUtf8IfValid(operand);
            std::vector<std::string> searched;
            if (!requestingDir.empty())
                searched.push_back(SearchedIncludePath(requestingDir, operandPath));
            for (const auto& dir : m_Dirs)
                searched.push_back(SearchedIncludePath(dir, operandPath));
            Logger::Log::Error("ShaderCompileService: #include \"{}\" (from '{}') {} — shaderc "
                               "will substitute EMPTY content. Searched: [{}]",
                               operand, requesting_source ? requesting_source : "<root>",
                               resolved ? "UNREADABLE" : "NOT FOUND", Join(searched, ", "));
        }
        m_OwnedStrings.emplace_back(operand);
        const std::string& nm = m_OwnedStrings.back();
        result->source_name = nm.c_str();
        result->source_name_length = nm.size();
        result->content = "";
        result->content_length = 0;
        result->user_data = nullptr;
        return result;
    }

    void ReleaseInclude(shaderc_include_result* data) override
    {
        delete data;
    }

private:
    std::vector<std::filesystem::path> m_Dirs;
    std::string m_DirsSignature;
    FlatMap<std::string, uint64_t>* m_OutIncludeHashes = nullptr;
    // Keeps the source names whose c_str() we hand to shaderc alive for the whole compile.
    // MUST be std::deque (not std::vector): shaderc holds those pointers across later
    // GetInclude calls (nested includes), and std::vector reallocation on a subsequent
    // emplace_back would invalidate them -> use-after-free / heap corruption in glslang's
    // SPIR-V generation. std::deque::push_back never invalidates references to existing
    // elements, so the pointers stay valid until the includer is destroyed.
    std::deque<std::string> m_OwnedStrings;
    // The held sources whose bytes shaderc reads in place: an announcement may empty the
    // cache mid-compile, and these keep the bytes alive until the includer is destroyed.
    std::vector<ShaderSourceCache::EntryPtr> m_OwnedEntries;
};

static shaderc_shader_kind ToShadercKind(ShaderStageKind k)
{
    switch (k)
    {
    case ShaderStageKind::Vertex:   return shaderc_vertex_shader;
    case ShaderStageKind::Fragment: return shaderc_fragment_shader;
    case ShaderStageKind::Compute:  return shaderc_compute_shader;
    case ShaderStageKind::Geometry: return shaderc_geometry_shader;
    case ShaderStageKind::Mesh:     return shaderc_mesh_shader;
    default:                        return shaderc_glsl_infer_from_source;
    }
}

// Per-stage compile floor: GL_EXT_mesh_shader can only be compiled at SPIR-V 1.6;
// other stages have no floor (1.5 compiles fine and loads on the widest range of
// drivers). This is a property of the shader/toolchain, not of any backend.
static ShaderCompileService::SpirvTarget StageMinSpirv(ShaderStageKind k)
{
    return k == ShaderStageKind::Mesh ? ShaderCompileService::SpirvTarget::Spirv_1_6
                                      : ShaderCompileService::SpirvTarget::Spirv_1_5;
}

// Emit at the backend's max SPIR-V version, raised to the stage's compile floor.
static ShaderCompileService::SpirvTarget ChooseSpirv(ShaderStageKind k)
{
    const ShaderCompileService::SpirvTarget backendMax =
        g_MaxBackendSpirv.load(std::memory_order_relaxed);
    const ShaderCompileService::SpirvTarget floor = StageMinSpirv(k);
    return static_cast<int>(floor) > static_cast<int>(backendMax) ? floor : backendMax;
}

static bool CompileOneStage(const ShaderStageCompileSpec& spec,
                            const ShaderProgramCompileRequest& req,
                            ShaderStageKind stageKind,
                            std::optional<shaderc::Compiler>& compiler,
                            std::vector<uint32_t>& outWords,
                            std::string& outDiagnostics,
                            FlatMap<std::string, uint64_t>* outIncludeHashes)
{
    const std::filesystem::path srcPath = spec.sourcePath.is_absolute() ? spec.sourcePath : (req.baseDirectory / spec.sourcePath);
    std::string sourceText;
    std::string readErr;
    if (!ResolveStageSource(spec, srcPath, sourceText, &readErr))
    {
        outDiagnostics = readErr;
        return false;
    }

    const bool isHlsl = IsHlslPath(srcPath);
    const bool isGlsl = IsGlslPath(srcPath);
    const bool isSlang = IsSlangPath(srcPath);
    if (!isHlsl && !isGlsl && !isSlang)
    {
        outDiagnostics = "Unknown shader source language for: " + PathToUtf8(srcPath);
        return false;
    }

    // GLSL/Slang entry point must be main (the backend binds pName "main";
    // the Slang lane also passes -entry main).
    if (isGlsl || isSlang)
    {
        if (!spec.entryPoint.empty() && ToLowerAscii(spec.entryPoint) != "main")
        {
            outDiagnostics = std::string(isSlang ? "Slang" : "GLSL") +
                             " entry point must be 'main' (got '" + spec.entryPoint + "')";
            return false;
        }
    }

    if (isSlang)
    {
        SlangLane::StageInput si{};
        si.sourcePath = srcPath;
        si.inlineSource = spec.inlineSource;
        si.stageKey = ToLowerAscii(spec.stage);
        si.defines = spec.defines;
        // Same effective search order as the GLSL FileIncluder: the source's
        // own directory (native for file compiles, appended for inline ones),
        // then req.includeDirs.
        si.includeDirs = req.includeDirs;
        si.includeDirs.push_back(srcPath.parent_path());
        si.targetSpirv16 = ChooseSpirv(stageKind) == ShaderCompileService::SpirvTarget::Spirv_1_6;
        si.scratchDir = req.cacheRoot / "SlangScratch";

        std::vector<std::string> moduleDeps;
        std::string diag;
        if (!SlangLane::CompileStage(si, outWords, diag, moduleDeps))
        {
            outDiagnostics =
                "Source: " + PathToUtf8(srcPath) + "\n" +
                "Stage: " + spec.stage + "\n" +
                "slang lane:\n" + diag;
            return false;
        }
        // Imported modules feed the same include-hash revalidation the GLSL
        // includer populates: a module edit flips the cached entry stale.
        if (outIncludeHashes)
        {
            for (const auto& dep : moduleDeps)
            {
                if (outIncludeHashes->Contains(dep))
                    continue;
                std::string bytes;
                std::string depErr;
                // Each dependency is a source cache key: UTF-8 text.
                if (!ReadShaderFileText(PathFromUtf8(dep), bytes, &depErr))
                {
                    outDiagnostics = "SlangLane: failed hashing module dependency '" + dep +
                                     "': " + depErr;
                    return false;
                }
                outIncludeHashes->InsertOrAssign(dep, HashShaderBytes(bytes.data(), bytes.size()));
            }
        }
        return true;
    }

    if (!compiler)
    {
        compiler.emplace();
        if (!compiler->IsValid())
        {
            compiler.reset();
            outDiagnostics = "Failed to initialize shaderc";
            return false;
        }
    }
    shaderc::CompileOptions options;
    // shaderc needs a target env paired with the SPIR-V version; that pairing is
    // internal toolchain plumbing. The emitted SPIR-V is either consumed directly
    // (Vulkan) or cross-compiled to MSL (Metal) by the backend.
    if (ChooseSpirv(stageKind) == ShaderCompileService::SpirvTarget::Spirv_1_6)
    {
        options.SetTargetEnvironment(shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_3);
        options.SetTargetSpirv(shaderc_spirv_version_1_6);
    }
    else
    {
        options.SetTargetEnvironment(shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_2);
        options.SetTargetSpirv(shaderc_spirv_version_1_5);
    }
    options.SetOptimizationLevel(shaderc_optimization_level_zero);

    if (isHlsl)
    {
        options.SetSourceLanguage(shaderc_source_language_hlsl);
    }
    else
    {
        options.SetSourceLanguage(shaderc_source_language_glsl);
    }

    for (const auto& d : spec.defines)
    {
        if (!d.empty())
            options.AddMacroDefinition(d);
    }

    // Include paths
    std::vector<std::filesystem::path> includeDirs = req.includeDirs;
    includeDirs.push_back(srcPath.parent_path());
    options.SetIncluder(std::make_unique<FileIncluder>(includeDirs, outIncludeHashes));

    const shaderc_shader_kind sk = ToShadercKind(stageKind);
    if (stageKind == ShaderStageKind::Mesh || sk == shaderc_glsl_infer_from_source)
    {
        outDiagnostics = "Stage not supported by shaderc in this build: " + spec.stage;
        return false;
    }

    shaderc::SpvCompilationResult result =
        compiler->CompileGlslToSpv(sourceText, sk, PathToUtf8(srcPath).c_str(),
                                   isHlsl ? spec.entryPoint.c_str() : "main",
                                   options);

    outDiagnostics = result.GetErrorMessage();
    if (result.GetCompilationStatus() != shaderc_compilation_status_success)
    {
        // Provide a useful diagnostic even when shaderc returns an empty message.
        if (outDiagnostics.empty())
        {
            outDiagnostics = "Shader compilation failed (no diagnostics from shaderc)";
        }
        outDiagnostics =
            "Source: " + PathToUtf8(srcPath) + "\n" +
            "Stage: " + spec.stage + "\n" +
            "Entry: " + (isHlsl ? spec.entryPoint : std::string("main")) + "\n" +
            "Defines: " + Join(spec.defines, ", ") + "\n" +
            "shaderc:\n" + outDiagnostics;
        return false;
    }

    outWords.assign(result.cbegin(), result.cend());
    return true;
}

#endif // shaderc

// One stage with its source file name and its defines: "vs:file [defines: A B]", or "fs:file [defines:]".
std::string DescribeStage(const ShaderStageCompileSpec& stage)
{
    const std::string defines = stage.defines.empty() ? std::string() : " " + Join(stage.defines, " ");
    return stage.stage + ":" + PathToUtf8(stage.sourcePath.filename()) + " [defines:" + defines + "]";
}

// Every stage of `req`, joined by ", ". The defines are the variant key in its compiled form (pass and
// material keywords, vertex layout, profile), so the text can be compared with what an offline cook asked for.
std::string DescribeStages(const ShaderProgramCompileRequest& req)
{
    return Join(req.stages | std::views::transform(DescribeStage), ", ");
}

// Serves the cached package at `pkgPath` into `out` when it exists, loads and is still valid for
// this request: every dependency the key could not cover (`closure` lists what it did) still hashes
// as recorded. A missing, unreadable or stale package returns false and leaves `out`'s payload empty.
bool TryServeCachedProgram(const std::filesystem::path& pkgPath, ShaderSourceKind kind,
                           const IncludeClosure& closure, ShaderProgramCompileResult& out)
{
    std::vector<uint8_t> bytes;
    if (!ReadShaderCacheFile(pkgPath, bytes))
        return false;
    ShaderPackage pkg{};
    if (ParseShaderPkgFromBytes(bytes, kind, pkg) != ShaderPackageReadResult::Read)
        return false;

    // Residual staleness check for dependencies the KEY cannot cover. Everything in
    // `closure.covered` is already keyed by content, so reaching this entry proves those bytes are
    // what was compiled. What remains are dependencies no textual #include scan can resolve (Slang
    // `import` modules recorded from slangc's depfile, macro-form directives), which still need a
    // content hash. There is deliberately no mtime shortcut: an mtime-preserving rewrite is
    // precisely the case that must be caught.
    //
    // Stale until proven fresh: a missing or unparseable cacheInfoJson, an unreadable include or a
    // hash mismatch recompiles. Recompiling needlessly costs time; serving stale SPIR-V is wrong.
    if (!pkg.cacheInfoJson.has_value() || pkg.cacheInfoJson->empty())
        return false;
    ShaderCacheInfo ci{};
    std::string ciErr;
    if (!ParseShaderCacheInfoJson(*pkg.cacheInfoJson, ci, &ciErr))
        return false;
    for (const auto& inc : ci.includes)
    {
        // An include folded into the key needs no re-read: the key match already proved it.
        if (inc.path.empty() || closure.covered.contains(inc.path))
            continue;
        // Through the shared source cache: the bytes held since the last announced edit, the same
        // ones a compile of this program would read now. The recorded path is UTF-8 text.
        const std::optional<std::filesystem::path> recorded = PathFromUtf8IfValid(inc.path);
        const ShaderSourceCache::EntryPtr cached =
            recorded ? ShaderSourceCache::Get().Read(*recorded, inc.path) : nullptr;
        if (!cached || cached->Hash != inc.hash64)
            return false;
    }

    // The recorded include set can exceed the scanned closure (Slang module imports, macro-form
    // directives): merge the extras so the exposed dependency list is ground truth.
    for (const auto& inc : ci.includes)
    {
        if (!inc.path.empty() && !closure.covered.contains(inc.path))
            out.includeClosurePaths.push_back(PathFromUtf8(inc.path));
    }
    out.meta = std::move(pkg.meta);
    out.stageBytes = std::move(pkg.stageBytes);
    out.cacheInfoJson = std::move(pkg.cacheInfoJson);
    return true;
}


// The program's content key: the key format and target, then per stage its stage, language, entry
// point, every define, its source bytes and the content of its #include closure, accumulated across
// stages into `closure`. Relocatable: nothing machine-specific enters (CompileProgramToCache states why).
bool ComputeProgramKeyWithClosure(const ShaderProgramCompileRequest& req, IncludeClosure& closure, std::string& key,
                                  std::string& error)
{
    uint64_t h = kShaderHashOffsetBasis;
    // Encode key-format version + chosen compile target so 1.2 and 1.3 builds
    // never collide in a shared cache (CacheKeyTarget).
    h = HashShaderString(h, std::string(ShaderCompileService::CacheKeyTarget()));
    // Accumulated across stages: vs and fs of one material share most of their
    // include closure, so a file already folded by an earlier stage need not be
    // read again — the key covers it either way.
    for (const auto& s : req.stages)
    {
        h = HashShaderString(h, ToLowerAscii(s.stage));
        const std::filesystem::path srcPath = s.sourcePath.is_absolute() ? s.sourcePath : (req.baseDirectory / s.sourcePath);
        // Of the source path, only its extension feeds the key: it selects the
        // source language (IsHlslPath/IsGlslPath/IsSlangPath). The name and the
        // directory are location, not content.
        //
        // The language string doubles as the compiler-lane discriminator:
        // "slang" is a NEW value (.slang previously hard-errored before any
        // cache write), so no pre-existing glsl/hlsl entry can alias a slang
        // key. The Slang lane additionally folds the external slangc's version
        // (the embedded shaderc needs no such fold: it only changes with an
        // engine rebuild, which the key-format version above accounts for).
        const bool stageIsSlang = IsSlangPath(srcPath);
        h = HashShaderString(h, IsHlslPath(srcPath) ? "hlsl" : (stageIsSlang ? "slang" : "glsl"));
        if (stageIsSlang)
        {
            // Reject up front (before any cache probe): with the lane off, a
            // .slang request must not serve a cache entry a flag-on run wrote.
            std::string laneErr;
            if (!SlangLane::EnsureAvailable(&laneErr))
            {
                error = laneErr;
                return false;
            }
            h = HashShaderString(h, SlangLane::KeyDiscriminator());
        }
        h = HashShaderString(h, s.entryPoint);
        for (const auto& d : s.defines)
            h = HashShaderString(h, d);

        // Hash source bytes as well: the in-memory source when provided, else the file.
        std::string bytes;
        std::string err;
        if (!ResolveStageSource(s, srcPath, bytes, &err))
        {
            error = err;
            return false;
        }
        h = HashShaderBytes(bytes.data(), bytes.size(), h);

        // Includes are compile inputs exactly as much as the top-level bytes:
        // fold their content too. This is what makes an mtime-preserving,
        // same-length edit of a surface shader or an engine include produce a
        // DIFFERENT key instead of relying on a staleness check to notice.
        // Content only — the resolved paths are machine-specific; scan order is
        // deterministic, so position carries the ordering the paths used to.
        std::vector<std::filesystem::path> searchDirs = req.includeDirs;
        searchDirs.push_back(srcPath.parent_path());
        const size_t foldedBefore = closure.paths.size();
        CollectIncludeClosure(bytes, srcPath, searchDirs, closure);
        for (size_t i = foldedBefore; i < closure.paths.size(); ++i)
            h = HashShaderBytes(&closure.hashes[i], sizeof(uint64_t), h);
    }
    key = FormatHex(h, kProgramKeyDigits);
    return true;
}

// Writes a compile failure to the caller's error, when it asks for one; an empty message reads as unknown.
void SetCompileError(std::string* outError, const std::string& message)
{
    if (!outError)
        return;
    *outError = message.empty() ? std::string("Unknown shader compile error") : message;
}

} // namespace

bool ShaderCompileService::ServeCachedProgram(const std::filesystem::path& shaderPkgPath, ShaderSourceKind kind,
                                              ShaderProgramCompileResult& out)
{
    out = ShaderProgramCompileResult{};
    out.outputDir = shaderPkgPath.parent_path();
    out.shaderPkgPath = shaderPkgPath;
    // No key was computed, so no include is proven by one: every dependency the package's cache
    // info records is revalidated by content.
    return TryServeCachedProgram(shaderPkgPath, kind, IncludeClosure{}, out);
}

bool ShaderCompileService::ComputeProgramKey(const ShaderProgramCompileRequest& req, std::string& outKey,
                                            std::string* outError)
{
    IncludeClosure closure{};
    std::string error;
    if (ComputeProgramKeyWithClosure(req, closure, outKey, error))
        return true;
    if (outError)
        *outError = error;
    return false;
}

bool ShaderCompileService::CompileProgramToCache(const ShaderProgramCompileRequest& req,
                                                ShaderSourceKind kind,
                                                ShaderProgramCompileResult& out,
                                                std::string* outError)
{
    auto tCompileStart = std::chrono::high_resolution_clock::now();
    out = ShaderProgramCompileResult{};

    if (req.cacheRoot.empty())
    {
        SetCompileError(outError, "ShaderCompileService: cacheRoot is empty");
        return false;
    }
    if (req.stages.empty())
    {
        SetCompileError(outError, "ShaderCompileService: no stages provided");
        return false;
    }

    // Compute a deterministic, content-derived cache key. Only true compile
    // inputs may enter: folding in anything diagnostic-only (debugName, the
    // source's file NAME) splits identical compilations into distinct entries,
    // so N same-source materials compile N times instead of hitting once.
    //
    // RELOCATABILITY IS A KEY INVARIANT: nothing machine-specific may enter.
    // Absolute paths — include roots, the source's directory, the resolved
    // spelling of each include — are all facts about WHERE the tree sits, not
    // about what gets compiled, so a cache cooked on one machine must address
    // identically on another. What the roots were a proxy for (which files an
    // #include resolves to) is measured directly by folding the closure's
    // CONTENT, so dropping them loses no discrimination.
    //
    // The source cache's generation before the first source is read: a compile
    // finishing under a later one may have read bytes the key never folded.
    const uint64_t sourceGeneration = ShaderSourceCache::Get().Generation();
    IncludeClosure closure{};
    std::string key;
    std::string keyError;
    if (!ComputeProgramKeyWithClosure(req, closure, key, keyError))
    {
        SetCompileError(outError, keyError);
        return false;
    }

    // Expose the scanned closure BEFORE any hit/compile/failure exit: every
    // path below (hit, fresh compile, failed compile) leaves the attempted
    // dependency set on the result for the shader-edit invalidation trigger.
    // The "<unreadable>" marker is key-folding detail only — strip it so the
    // exposed list holds plain paths. Each entry is a source cache key: UTF-8 text.
    out.includeClosurePaths.reserve(closure.paths.size());
    for (const std::string& p : closure.paths)
    {
        static constexpr std::string_view kUnreadable = "<unreadable>";
        std::string_view sourceKey = p;
        if (sourceKey.ends_with(kUnreadable))
            sourceKey.remove_suffix(kUnreadable.size());
        out.includeClosurePaths.push_back(PathFromUtf8(sourceKey));
    }


    // Cache hit: the roots ShaderCacheProbeRoots gives, in order, with the writable root last. Fixed file
    // name inside the key-named directory: the package path is cache addressing, so debugName
    // (diagnostics/log output only) must not decide whether a same-key request hits.
    const std::vector<std::filesystem::path> probedRoots =
        ShaderCacheProbeRoots(req.readOnlyCacheRoots, req.cacheRoot);
    for (const std::filesystem::path& root : probedRoots)
    {
        out.outputDir = root / key;
        out.shaderPkgPath = out.outputDir / "program.shaderpkg";
        if (TryServeCachedProgram(out.shaderPkgPath, kind, closure, out))
        {
            const auto ms = std::chrono::duration<double, std::milli>(
                std::chrono::high_resolution_clock::now() - tCompileStart).count();
            if (ms > 5.0)
                Logger::Log::Info("[ShaderCache] HIT '{}': {:.1f}ms", req.debugName, ms);
            return true;
        }
    }

    // Genuine miss, compiled into the writable root (out.outputDir, the last root
    // probed). Only now does a compiler become a requirement: a runtime built
    // without one (wasm) serves cooked entries perfectly well, and gating on the
    // compiler before the probe would make every cooked cache unusable there.
    // Name the key so the miss is actionable: it is the exact directory the
    // offline cook must have produced.
    if (!IsCompilerAvailable())
    {
        // The key folds the per-stage defines and source bytes, so a miss that
        // "should" have been cooked is almost always a define or source-text
        // skew between the cook and this runtime — list the defines so the two
        // sides can be diffed from this one message.
        SetCompileError(outError,
                        "ShaderCompileService: no cooked program for '" + req.debugName + "' (" + DescribeStages(req) +
                            ") and this runtime has no shader compiler. Expected " +
                            PathToNativeUtf8(probedRoots.front() / key / "program.shaderpkg") +
                            ". Cook this variant offline (Tools/MaterialVariantCook) and ship the cache root"
                            " with the content, or run on a build that has shaderc.");
        return false;
    }

#if defined(RENDERING_HAS_SHADERC) && RENDERING_HAS_SHADERC
    const FramePipelineWork::CompileScope compileScope(req.debugName);

    // Compile all stages. The compiler emits SPIR-V and nothing else, so this
    // arm ignores `kind`: the package it writes carries SPIR-V chunks only, and
    // a Wgsl-kind caller that lands here has an un-cooked program.
    std::unordered_map<std::string, std::vector<uint8_t>> spvBytes;
    std::vector<StageReflectionResult> reflectedStages;
    reflectedStages.reserve(req.stages.size());
    FlatMap<std::string, uint64_t> includeHashes;

    // The last shaderc compiler releases glslang's process tables. Reuse it across
    // stages and any synchronous batch, with fresh options for each stage.
    std::optional<shaderc::Compiler> localCompiler;
    auto& compiler = CompilerBatch::Current ? CompilerBatch::Current->Compiler : localCompiler;
    for (const auto& stageSpec : req.stages)
    {
        const std::string stageKey = ToLowerAscii(stageSpec.stage);
        ShaderStageKind stageKind{};
        std::string stageErr;
        if (!MapStage(stageKey, stageKind, stageErr))
        {
            SetCompileError(outError, stageErr);
            return false;
        }

        std::vector<uint32_t> words;
        std::string diag;
        if (!CompileOneStage(stageSpec, req, stageKind, compiler, words, diag, &includeHashes))
        {
            SetCompileError(outError, "Compile failed (" + stageKey + "):\n" + diag);
            return false;
        }

        // Keep SPIR-V bytes in-memory; we package them into a single .shaderpkg.
        std::vector<uint8_t> bytes(words.size() * sizeof(uint32_t));
        if (!bytes.empty())
            std::memcpy(bytes.data(), words.data(), bytes.size());
        spvBytes[stageKey] = std::move(bytes);

        // Reflect
        StageReflectionResult rr{};
        ReflectionOptions ro{};
        std::string reflErr;
        if (!ReflectSpirv(stageKind, words.data(), words.size(), ro, rr, &reflErr))
        {
            SetCompileError(outError, "Reflection failed (" + stageKey + "): " + reflErr);
            return false;
        }
        reflectedStages.push_back(std::move(rr));
    }

    {
        auto ms = std::chrono::duration<double, std::milli>(
            std::chrono::high_resolution_clock::now() - tCompileStart).count();
        // A runtime that ships a cooked cache compiles only what the cook missed; the stages and
        // their defines name the missed key so it can be added to the cook.
        Logger::Log::Info("[ShaderCache] COMPILE '{}': {:.1f}ms ({} stages: {})", req.debugName, ms,
                          req.stages.size(), DescribeStages(req));
    }

    // Merge compiler-recorded dependencies the textual scan cannot resolve
    // (Slang module imports, macro-form includes) into the exposed closure.
    for (const auto& kv : includeHashes)
    {
        // Each key is a source cache key: UTF-8 text.
        if (!closure.covered.contains(kv.first))
            out.includeClosurePaths.push_back(PathFromUtf8(kv.first));
    }

    // Merge and validate metadata
    ShaderMeta meta = MergeStages(reflectedStages);
    {
        auto report = ValidateShaderMeta(meta, 128);
        if (report.HasErrors())
        {
            if (outError)
            {
                std::string msg = "ShaderMeta validation failed: ";
                for (const auto& i : report.Issues)
                {
                    if (i.Severity == IssueSeverity::Error)
                    {
                        msg += i.Code + ": " + i.Message + "; ";
                    }
                }
                SetCompileError(outError, msg);
            }
            return false;
        }
    }

    out.meta = std::move(meta);

    // Record ONLY the dependencies the key could not cover — Slang module
    // imports and macro-form directives, which no textual scan resolves. A
    // covered include is proven by the key match itself, and recording its
    // absolute path here would put a machine-specific fact into the package and
    // make a relocated cache fail revalidation on a file that has not changed.
    {
        ShaderCacheInfo ci{};
        for (const auto& kv : includeHashes)
        {
            if (closure.covered.contains(kv.first))
                continue;
            ShaderCacheInfo::Include inc{};
            inc.path = kv.first;
            inc.hash64 = kv.second;
            ci.includes.push_back(std::move(inc));
        }
        const std::string ciJson = BuildShaderCacheInfoJson(ci);
        if (!ciJson.empty())
            out.cacheInfoJson = ciJson;
        else
            out.cacheInfoJson.reset();
    }

    // An edit announced between the key and the end of the compile may have
    // reached the compile but not the key: both read the source cache, which the
    // announcement emptied. The program is still this request's result, but
    // stored, it would be served to whoever keys the pre-edit bytes later (an
    // undo, a revert) as SPIR-V built from the edit.
    if (ShaderSourceCache::Get().Generation() != sourceGeneration)
    {
        Logger::Log::Info("[ShaderCache] NOT STORED '{}': a shader source edit was announced during its compile",
                          req.debugName);
    }
    else
    {
        std::error_code ec;
        std::filesystem::create_directories(out.outputDir, ec);
        std::string saveErr;
        if (!SaveShaderPkg(out.shaderPkgPath, out.meta, spvBytes, out.cacheInfoJson, &saveErr))
        {
            SetCompileError(outError, saveErr.empty() ? "Failed to save .shaderpkg" : saveErr);
            return false;
        }
    }
    out.stageBytes = std::move(spvBytes);

    g_TotalCompilations.fetch_add(1, std::memory_order_relaxed);
    return true;
#else
    // Never reached: IsCompilerAvailable() is false in a build with no compiler,
    // so a miss already returned above.
    return false;
#endif
}

void NotifyShaderSourcesChanged()
{
    ShaderSourceCache::Get().InvalidateAll();
}

}} // namespace GameEngine::Rendering
