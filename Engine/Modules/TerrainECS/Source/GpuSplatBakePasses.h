#pragma once

#include "TerrainECS/TerrainGpuBake.h"

#include "Rendering/Core/Device.h"
#include "Rendering/Core/Handle.h"
#include "Types/Types.h"

#include <filesystem>
#include <span>
#include <string>

namespace GameEngine::Rendering
{
class CommandList;
struct ShaderProgramCompileRequest;
} // namespace GameEngine::Rendering

namespace GameEngine::TerrainECS
{

/// The three splat passes of the GPU atlas bake (terrain_height_bake.comp): the row weights over each
/// dispatch's window, the border box's row sums, and the composite into the splat atlas. The render
/// feature and the GPU parity tests record them through Record, on one descriptor layout.
class GpuSplatBakePasses
{
public:
    /// The tile-local samples a splat dispatch measures, as MakeSplatWindow in terrain_height_bake.comp: the rect grown
    /// by the border box radius and clipped to the lattice. The weights pass runs one thread a sample of it, the
    /// row-sum pass one a column of the rect on each of its rows.
    struct Window
    {
        int32 MinX = 0;
        int32 MinZ = 0;
        uint32 Width = 0;
        uint32 Height = 0;
    };

    /// The bytes of the scratch between the passes: one float a rule and window sample, and two words
    /// a rule, rect column and window row.
    struct ScratchBytes
    {
        size_t Weights = 0;
        size_t RowSums = 0;
    };

    /// What the passes bind. The rule, condition and modifier buffers hold at least one element each.
    struct Bindings
    {
        Rendering::TextureViewHandle Height;
        Rendering::TextureViewHandle Splat;
        Rendering::BufferHandle Rules;
        size_t RuleBytes = 0;
        Rendering::BufferHandle Conditions;
        size_t ConditionBytes = 0;
        Rendering::BufferHandle Modifiers;
        size_t ModifierBytes = 0;
        Rendering::BufferHandle Weights;
        size_t WeightBytes = 0;
        Rendering::BufferHandle RowSums;
        size_t RowSumBytes = 0;
    };

    static Window WindowOf(const TerrainHeightBakePush& push);

    /// The scratch the largest dispatch of `dispatches` needs, for `ruleCount` rows (at least one).
    static ScratchBytes ScratchBytesOf(std::span<const GpuHeightBakeDispatch> dispatches, uint32 ruleCount);

    /// The descriptor layout of the three pipelines and of the set that Record binds.
    static Rendering::DescriptorSetLayoutDesc LayoutDesc();

    /// Orders a compute pass after the one before it on `cl`, both ways: its reads see the earlier
    /// writes, and its writes wait for the earlier reads.
    static void OrderComputePasses(Rendering::CommandList* cl);

    /// The compile request that every kernel of terrain_height_bake.comp in `shaderDir` (the CBT shader folder)
    /// shares: its debug name, directory, cache and include roots, with no stage. The caller adds the stage.
    static Rendering::ShaderProgramCompileRequest BakeCompileRequest(const std::filesystem::path& shaderDir);

    /// Compiles the three kernels of `base` (its directories and cache) into pipelines. False with
    /// the reason in `error` when one fails; the passes are then not valid.
    bool Create(Rendering::IDevice& device, const Rendering::ShaderProgramCompileRequest& base, std::string& error);

    bool IsValid() const;

    /// Records the passes of each dispatch with `ruleCount` rows, with a barrier between passes and between tiles.
    /// The caller moves the splat image to UnorderedAccess before and back after. Returns the tiles recorded: 0 when
    /// the scratch of `bindings` is smaller than ScratchBytesOf needs.
    uint32 Record(Rendering::IDevice& device, Rendering::CommandList* cl, const Bindings& bindings,
                  std::span<const GpuHeightBakeDispatch> dispatches, uint32 ruleCount) const;

private:
    Rendering::PipelineHandle m_WeightsPipeline{};
    Rendering::PipelineHandle m_RowsPipeline{};
    Rendering::PipelineHandle m_CompositePipeline{};
};

} // namespace GameEngine::TerrainECS
