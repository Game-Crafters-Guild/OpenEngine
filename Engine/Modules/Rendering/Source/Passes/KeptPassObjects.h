#pragma once

// The pipelines and the descriptor set that the tonemap and the sRGB encode passes keep per device.
// Private to the Rendering module: the pass sources define them and the module's tests read them.

#include "Rendering/Core/Handle.h"
#include "Rendering/Core/Pipeline/PipelineIdentifiers.h"

namespace GameEngine {
namespace Rendering {

class IDevice;
struct CubeLutGpuBindingState;

namespace Passes {

/// The encode pipeline of this device, made at the first call and kept until
/// CleanupSRGBEncodePassForDevice. Invalid while the shader package is not ready;
/// a later call tries again. AddSRGBEncodePassRG declares its pass with it.
GraphicsPipelineId GetOrCreateSRGBEncodePipeline(IDevice& device);

/// The tonemap pipeline of this device, made at the first call and kept until
/// CleanupTonemapPassForDevice. Invalid while the shader package is not ready;
/// a later call tries again. AddTonemapPassRG declares its pass with it.
GraphicsPipelineId GetOrCreateTonemapPipeline(IDevice& device);

/// The tonemap's set 0 for `source` and `lut` (an invalid LUT texture binds the identity table),
/// in the layout that GetOrCreateTonemapPipeline keeps. The device returns the same set while the
/// writes stay the same. Invalid before that pipeline exists. AddTonemapPassRG's record binds it.
DescriptorSetHandle GetOrCreateTonemapDescriptorSet(IDevice& device, TextureHandle source,
                                                    const CubeLutGpuBindingState& lut);

} // namespace Passes
} // namespace Rendering
} // namespace GameEngine
