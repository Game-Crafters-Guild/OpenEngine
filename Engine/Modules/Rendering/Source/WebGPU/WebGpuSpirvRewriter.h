#pragma once

// Prepares SPIR-V modules for wgpu-native's naga frontend: splits combined image samplers,
// strips NonReadable from storage buffers, and copies non-constant atomic operands into the
// atomic's block. Private to the Rendering module.

#include <cstdint>
#include <span>
#include <vector>

namespace GameEngine::Rendering
{

class WebGpuSpirvRewriter
{
  public:
    /// Rewrites `words` for wgpu-native ingestion, placing split samplers at
    /// `binding + samplerBindingOffset`. Returns an empty vector when the
    /// module already needs no rewrite or cannot be rewritten.
    static std::vector<uint32_t> PrepareForWgpu(std::span<const uint32_t> words,
                                                uint32_t samplerBindingOffset);
};

} // namespace GameEngine::Rendering
