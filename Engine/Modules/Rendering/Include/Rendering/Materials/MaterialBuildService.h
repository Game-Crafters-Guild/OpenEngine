#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"

namespace GameEngine::Rendering
{
struct ShaderPackage;
enum class ShaderSourceKind : uint8_t;

struct ShaderPackageDeleter
{
    void operator()(ShaderPackage* p) const noexcept;
};

struct MaterialBuildResult
{
    bool success = false;
    std::vector<std::string> errors;

    // Cached output location (typically under <workspace>/.Cache/Shaders/...).
    std::filesystem::path generatedShaderPkgPath;

    // The key a program index addresses this variant by: a hash of the build's inputs once the
    // variant key is derived (the material's source identity, the derived variant key, the shader
    // references and the user keywords in authored order), set before composition and kept on
    // every later failure; 0 when the build stopped earlier. A cook records it beside the package
    // it built (ShaderProgramIndex).
    uint64_t programIndexKey = 0;
    // The device shader inputs this variant's program reads (DeviceShaderInputsReadBy). A cook records them with
    // the key, so a runtime can count the cooked programs its device composes as the cook's device did.
    DeviceShaderInputMask programIndexDeviceInputs = 0;

    // Populated on success.
    std::unique_ptr<ShaderPackage, ShaderPackageDeleter> package;

    // The exact GLSL each stage was compiled from, and the macro definitions it
    // was compiled with. Populated as soon as composition succeeds — including
    // on a later compile failure. The web variant cook re-runs this same text
    // through the browser toolchain (glslc/naga/tint), so it must be the text
    // the SPIR-V came from rather than a recomposition of it. Empty when the
    // program came from the context's program index, which composes nothing;
    // that package then carries no declared-property table either (only the
    // editor's material inspector reads one).
    std::string composedVertexSource;
    std::string composedFragmentSource;
    std::vector<std::string> composedDefines;
    // The include roots the composed source's #include literals are spelled
    // against (BuildMaterialIncludeRoots): whatever re-runs that text hands
    // these to its includer. Populated alongside the composed source.
    std::vector<std::filesystem::path> composedIncludeRoots;

    // Every file the build read beyond the composed source itself: the adapter
    // template files (inlined into the composed source, so they never appear as
    // #include directives) plus the compile service's include closure — which
    // covers the surface shader, the vertex modifier, and every transitive
    // include. Absolute, lexically normal. Populated whenever the build reached
    // the compile service, INCLUDING on stage-compile failure (see
    // ShaderProgramCompileResult::includeClosurePaths); empty when composition
    // itself failed, and only the package's recorded extras when the program
    // came from the program index. Feeds the shader-edit invalidation trigger.
    std::vector<std::filesystem::path> includeClosurePaths;
};

// Builds (compiles + reflects) a parsed material document into a shader package.
// `context` provides pre-resolved paths for the adapter shader directory, cache
// root, and include directories -- the caller (Engine/Editor) resolves these via
// AssetManager so the Rendering module stays independent of the asset system.
// `pipelineKeywords` are merged into the variant key -- they represent pipeline-level
// decisions (e.g. ForwardPlus, Instanced) that are not intrinsic to the material.
// `kind` is the shader form the consuming device ingests
// (IDevice::PreferredShaderSource) and decides what the returned package's
// stage bytes carry -- see ShaderCompileService::CompileProgramToCache.
MaterialBuildResult BuildMaterialToShaderPackage(const GameEngine::MaterialDocument& doc,
                                                 const std::filesystem::path& materialPath,
                                                 const std::string& debugName,
                                                 const MaterialBuildContext& context,
                                                 ShaderSourceKind kind,
                                                 MaterialKeyword pipelineKeywords = MaterialKeyword::None,
                                                 VertexAttributeFlags meshVertexFlags = VertexAttributeFlags::None);

// The content key of the program a build of `doc` with these keywords and vertex flags composes, by
// ShaderCompileService::ComputeProgramKey, with each define named in `droppedDefines` left out of every
// stage. The far form's bake keys its capture program this way and leaves out the process-wide profile
// defines, so the editor and the build compute one key. Composes and reads sources; compiles nothing.
bool ComputeMaterialProgramKey(const GameEngine::MaterialDocument& doc, const std::filesystem::path& materialPath,
                               const MaterialBuildContext& context, MaterialKeyword pipelineKeywords,
                               VertexAttributeFlags meshVertexFlags, std::span<const std::string_view> droppedDefines,
                               std::string& outKey, std::vector<std::string>& errors);
} // namespace GameEngine::Rendering
