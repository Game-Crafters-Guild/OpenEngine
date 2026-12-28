#pragma once

#include "Ocean/OceanTypes.h"

#include "Rendering/Core/Handle.h"
#include "Rendering/Core/Pipeline/PipelineIdentifiers.h"
#include "Rendering/Core/Device.h" // DescriptorSetDesc

#include <cstdint>

namespace GameEngine::Rendering
{
class IDevice;
class CommandList;
} // namespace GameEngine::Rendering

namespace GameEngine::Rendering::RenderGraph
{
class RGFrame;
struct RGTexture;
} // namespace GameEngine::Rendering::RenderGraph

namespace GameEngine::Ocean
{

// Turns a wind spectrum into a tileable displacement cascade array via FFT, a
// faithful port of the reference's compute chain (SpectrumInit -> SpectrumUpdate ->
// butterfly IFFT rows -> cols). Owns its GPU textures (stable handles, so the
// displacement can be bound on the ocean surface draw) and compute pipelines.
//
// OceanRenderFeature holds one instance for the ocean and one per local stream
// (m_LocalFFT). RecordDispatch() records all passes inside one render-graph pass; the
// surface samples GetDisplacementTexture() (Repeat/Linear) and sums the cascades.
class OceanFFT
{
public:
    ~OceanFFT();

    bool Initialize(::GameEngine::Rendering::IDevice* device);
    // Asks the device for the pipelines that the next RecordDispatch binds. The builds run off the
    // calling thread.
    void RequestPipelines(::GameEngine::Rendering::IDevice& device) const;
    bool IsReady() const { return m_Ready; }

    // Per-frame parameters (filled by OceanExtractionSystem). spectrumDirty forces
    // the otherwise-cached H0 spectrum-init to re-run (wind/spectrum changed).
    void SetParams(const OceanFFTParamsGPU& params, bool spectrumDirty);

    /// Fills the upload for RecordDispatch and returns the number of displacement layers to sum.
    /// A pending spectrum change needs all layers. The texture layout and the surface wavelength
    /// filter always use the full cascade count.
    uint32 FillParams(OceanFFTParamsGPU& out);

    // Records SpectrumInit (when dirty) -> SpectrumUpdate -> FFT rows -> FFT cols,
    // with barriers, leaving the displacement array sampleable by the world pass.
    // All four dispatches bind the same params. Params come from the frame's
    // upload ring (FillParams above) — no per-class buffer ring. A spectrum change
    // transforms every cascade; later frames transform only the cascades with energy.
    void RecordDispatch(::GameEngine::Rendering::IDevice* device,
                        ::GameEngine::Rendering::CommandList* cl,
                        ::GameEngine::Rendering::BufferHandle paramsBuffer,
                        uint64 paramsOffset);

    ::GameEngine::Rendering::TextureHandle GetDisplacementTexture() const { return m_Displacement; }
    ::GameEngine::Rendering::SamplerHandle GetSampler() const { return m_Sampler; }
    uint32 GetCascadeCount() const { return kOceanFFTCascades; }

    // Import the displacement into the frame's render graph at its resting
    // state (created at ShaderResource; every dispatching frame restores it).
    // Dedups by physical handle — producer and consumer arms may both import.
    ::GameEngine::Rendering::RenderGraph::RGTexture ImportDisplacementRG(
        ::GameEngine::Rendering::RenderGraph::RGFrame& frame) const;

private:
    friend class OceanRenderFeature;
    friend struct OceanFFTTestAccess;

    /// Until a full refresh replaces the old displacement, any layer can still contain waves.
    uint32 GetLayersToSum() const
    {
        return m_SpectrumDirty ? kOceanFFTCascades : m_CascadesWithEnergy;
    }

    // How many cascades, counted from the smallest, can hold wave energy for these spectrum
    // params. In each larger cascade the wind term of the initial spectrum is exactly zero
    // at every texel, so its update and transform write only zeros for all time.
    static uint32 CascadesWithEnergy(const OceanFFTParamsGPU& params);

    bool CreateTextures();
    bool CreateButterflyTable();
    bool CompilePipelines();

    // Records one compute pass: bind UBO (binding 0) + the given storage images,
    // then dispatch. images[i] binds at slots[i]. Returns false when the
    // pipeline or descriptor set is unavailable. A pass with zero layers has no work and returns true.
    bool TryRecordPass(::GameEngine::Rendering::IDevice* device,
                       ::GameEngine::Rendering::CommandList* cl,
                       ::GameEngine::Rendering::ComputePipelineId pipeline,
                       const ::GameEngine::Rendering::DescriptorSetDesc& setDesc,
                       ::GameEngine::Rendering::BufferHandle paramsBuffer,
                       uint64 paramsOffset,
                       const ::GameEngine::Rendering::TextureHandle* images,
                       const uint32* slots, uint32 imageCount,
                       uint32 groupsX, uint32 groupsY, uint32 groupsZ);

    ::GameEngine::Rendering::IDevice* m_Device = nullptr;
    bool m_Ready = false;
    bool m_SpectrumDirty = true;
    bool m_DisplacementWritten = false;
    // The usage that CreateTextures adds to each cascade texture. The engine reads no FFT texture back; a test that
    // copies them adds TransferSrc before Initialize.
    ::GameEngine::Rendering::TextureUsage m_ExtraTextureUsage = ::GameEngine::Rendering::TextureUsage::None;
    // The staged shader that CompilePipelines finds first; its folder holds the other FFT shaders. A test names a file
    // that is not staged, so the init fails as with a missing shader.
    const char* m_FirstShaderFile = "ocean_fft_spectrum_init.comp";
    // FillParams sets it from the params of each spectrum change (CascadesWithEnergy).
    uint32 m_CascadesWithEnergy = kOceanFFTCascades;
    uint32 m_DispatchedCascades = 0;

    // Each array has kOceanFFTCascades layers. Only the displacement is full size.
    // The rgba32f spectrum stores the central band. The row pass expands it to full width.
    ::GameEngine::Rendering::TextureHandle m_H0;          // rgba32f (ampPos, ampNeg)
    ::GameEngine::Rendering::TextureHandle m_SpecH;       // spectral height
    ::GameEngine::Rendering::TextureHandle m_SpecX;       // spectral displaceX
    ::GameEngine::Rendering::TextureHandle m_SpecZ;       // spectral displaceZ
    ::GameEngine::Rendering::TextureHandle m_TmpH;        // after row pass
    ::GameEngine::Rendering::TextureHandle m_TmpX;
    ::GameEngine::Rendering::TextureHandle m_TmpZ;
    ::GameEngine::Rendering::TextureHandle m_Displacement; // rgba16f (dispX, height, dispZ)
    ::GameEngine::Rendering::TextureHandle m_Butterfly;    // rgba32f res x passes twiddles
    ::GameEngine::Rendering::SamplerHandle m_Sampler;      // repeat/linear for surface sampling

    ::GameEngine::Rendering::ComputePipelineId m_InitPipe{};
    ::GameEngine::Rendering::ComputePipelineId m_UpdatePipe{};
    ::GameEngine::Rendering::ComputePipelineId m_FFTHPipe{};
    ::GameEngine::Rendering::ComputePipelineId m_FFTVPipe{};

    ::GameEngine::Rendering::DescriptorSetDesc m_InitSetDesc;
    ::GameEngine::Rendering::DescriptorSetDesc m_UpdateSetDesc;
    ::GameEngine::Rendering::DescriptorSetDesc m_FFTHSetDesc;
    ::GameEngine::Rendering::DescriptorSetDesc m_FFTVSetDesc;

    OceanFFTParamsGPU m_Params;
};

} // namespace GameEngine::Ocean
