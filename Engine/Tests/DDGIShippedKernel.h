#pragma once

// A shipped DDGI compute kernel, loaded from its package exactly as
// DDGIProbeFeature::LoadKernel loads it, so GPU tests exercise the bytes the
// engine runs. Bindings are resolved by reflected name rather than by number.

#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Materials/MaterialHelper.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "TestTempDir.h"

#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

struct DDGIShippedKernel
{
    static constexpr uint32_t kMissingBinding = ~0u;

    GameEngine::Rendering::ShaderMeta Meta;
    GameEngine::Rendering::DescriptorSetLayoutDesc Layout;
    GameEngine::Rendering::PipelineHandle Pipeline;

    // Set-0 binding the kernel declares under `name`, or kMissingBinding.
    uint32_t Binding(std::string_view name) const
    {
        for (const auto& set : Meta.Sets)
            if (set.Set == 0)
                for (const auto& binding : set.Bindings)
                    if (binding.Name == name)
                        return binding.Binding;
        return kMissingBinding;
    }
};

// Makes the pipeline and the set-0 layout of `out` from compiled compute bytes and out.Meta.
inline bool BuildDDGIKernelPipeline(GameEngine::Rendering::IDevice& device, const std::string& name,
                                    std::vector<uint8_t> computeBytes, DDGIShippedKernel& out, std::string& error)
{
    using namespace GameEngine::Rendering;
    ComputePipelineDesc desc{};
    desc.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(computeBytes));
    desc.DebugName = name;
    const auto keepSetZero = [&out](uint32_t set, DescriptorSetLayoutDesc& layout)
    {
        if (set == 0)
            out.Layout = layout;
    };
    MaterialHelper::ApplyShaderMetaToComputeDesc(device, out.Meta, desc, MaterialBuilder::MergeMode::Auto,
                                                 {true, 128}, keepSetZero, &error);
    out.Pipeline = device.GetOrCreateComputePipeline(device.InternComputePipeline(std::move(desc)));
    if (!out.Pipeline.IsValid())
    {
        error = name + ": pipeline creation failed " + error;
        return false;
    }
    return true;
}

// Loads "Shaders/<name>.shaderpkg". Returns false with `error` set when the
// package or its pipeline is unavailable.
inline bool LoadDDGIShippedKernel(GameEngine::Rendering::IDevice& device, const std::string& name,
                                  DDGIShippedKernel& out, std::string& error)
{
    using namespace GameEngine::Rendering;
    ShaderPackage package{};
    const std::string path = "Shaders/" + name + ".shaderpkg";
    if (!LoadShaderPkg(path, device.PreferredShaderSource(), package, &error))
        return false;
    const auto compute = package.stageBytes.find("cs");
    if (compute == package.stageBytes.end() || compute->second.empty())
    {
        error = path + " has no compute stage";
        return false;
    }
    out.Meta = std::move(package.meta);
    return BuildDDGIKernelPipeline(device, name, std::move(compute->second), out, error);
}

#ifdef GE_RENDERER_REPO_ROOT
// Compiles a test's compute source with the engine's shader folder as its include root, so the
// source can include "Includes/..." as the shipped kernels do.
inline bool CompileInlineComputeWithEngineIncludes(const GameEngine::Rendering::IDevice& device, const char* source,
                                                   const char* fileName,
                                                   GameEngine::Rendering::ShaderProgramCompileResult& outCompiled,
                                                   std::string& outErr)
{
    using namespace GameEngine::Rendering;
    GameEngine::TestUtils::ScopedTempDir cacheDir(GameEngine::TestUtils::MakeUniqueTempDirectory("gi-cache-test-spv"));
    const std::filesystem::path shaderRoot =
        std::filesystem::path(GE_RENDERER_REPO_ROOT) / "Engine/Modules/Rendering/Shaders";
    ShaderProgramCompileRequest req{};
    req.debugName = fileName;
    req.baseDirectory = shaderRoot;
    req.cacheRoot = cacheDir.Path();
    ShaderStageCompileSpec stage{};
    stage.stage = "cs";
    stage.sourcePath = shaderRoot / fileName;
    stage.inlineSource = source;
    req.stages.push_back(std::move(stage));
    return ShaderCompileService::CompileProgramToCache(req, device.PreferredShaderSource(), outCompiled, &outErr);
}

// Compiles a test's compute source (see above) into a kernel bound by reflected name, as a shipped one.
inline bool LoadDDGIInlineKernel(GameEngine::Rendering::IDevice& device, const char* source, const char* fileName,
                                 DDGIShippedKernel& out, std::string& error)
{
    GameEngine::Rendering::ShaderProgramCompileResult compiled{};
    if (!CompileInlineComputeWithEngineIncludes(device, source, fileName, compiled, error))
        return false;
    const auto compute = compiled.stageBytes.find("cs");
    if (compute == compiled.stageBytes.end() || compute->second.empty())
    {
        error = std::string(fileName) + " has no compute stage";
        return false;
    }
    out.Meta = std::move(compiled.meta);
    return BuildDDGIKernelPipeline(device, fileName, std::move(compute->second), out, error);
}
#endif
