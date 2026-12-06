#pragma once

// A 1x1 draw of the shipped tonemap.frag.spv through MaterialBuilder's pipeline, driven by the same
// push constants the render passes write (by member name, from SPIR-V reflection). The target is
// R32G32B32A32_FLOAT, so values above 1 and below 8-bit steps survive readback exactly.

#include "Rendering/Core/Device.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"
#include "Rendering/Utils/CubeLut/CubeLutGpuUpload.h"

#include <cstdint>
#include <string>

#include <gtest/gtest.h>

namespace GameEngine::Rendering::TonemapShaderRigTesting
{

// tonemap.frag's `look` push constant: the three looks (Components::Look) and the no-look debug arm a
// view selects (Passes::kTonemapNoLookArm).
enum class Mode : int
{
    Neutral = 0,
    Filmic = 1,       // ACES 2
    Photographic = 2, // AgX
    NoLook = 3,
};

const char* ModeName(Mode mode);

// `outEncoding` push constant. 4 = HDR display-referred linear (headroom); 1 = SDR display-referred
// linear, undithered (what the main SDR chain uses, TonemapPass.h).
constexpr int kEncodingHdrLinear = 4;
constexpr int kEncodingSdrLinear = 1;

// The rig's display. 1.0 in shader units is paper white, so outputMax is 1000/203 == 4.9261.
constexpr float kPaperWhiteNits = 203.0f;
constexpr float kPanelPeakNits = 1000.0f;
constexpr float kOutputMax = kPanelPeakNits / kPaperWhiteNits;

struct Rgb
{
    float R = 0.0f, G = 0.0f, B = 0.0f;

    float Peak() const;
};

std::string Fmt(const Rgb& c);

// The Cube LUT the pass samples.
enum class RigLut
{
    None,             // the identity tables at intensity 0: no LUT effect on the volume
    Half,             // a 2x2x2 table mapping every colour to half of itself
    Square,           // a 33^3 table mapping each channel x to x * x: a tone curve, not a scale
    IdentityFallback, // what a LUT slot holds when its file is missing or fails to load, at intensity 1
};

struct TonemapParams
{
    float Exposure = 1.0f;
    Mode Look = Mode::Neutral;
    int DitherMode = 0;
    int OutEncoding = kEncodingHdrLinear;
    float PaperWhiteNits = kPaperWhiteNits;
    float MaxOutputNits = kPanelPeakNits;
    int PreserveAlpha = 0;
    int UseAutoExposure = 0;
    RigLut Lut = RigLut::None;
    // uExposure: the auto exposure's linear scale (read when UseAutoExposure is 1) and the pre-exposure
    // P the input is stored at (0 reads as 1).
    float ExposureScale = 1.0f;
    float PreExposure = 0.0f;
};

class TonemapRig
{
  public:
    // `fatal` tells "this machine has no GPU" (a legitimate skip) from "the thing under test is
    // missing or broken" (never a skip).
    bool Init(std::string& why, bool& fatal);

    // Runs tonemap.frag once on a 1x1 stored scene colour and returns its RGB output.
    Rgb Run(const Rgb& stored, const TonemapParams& params);

    void Shutdown();

    IDevice* Device() const { return m_Device; }

  private:
    void DestroyTexture(TextureHandle& handle);
    void DestroyBuffer(BufferHandle& handle);
    void DestroySampler(SamplerHandle& handle);
    void DestroyLut(CubeLutGpuTextures& lut);
    bool BindDescriptors(const PipelineDesc& pd, std::string& why);
    void WriteExposureState(const TonemapParams& params);
    // The binding and intensity the pass is given for each rig LUT. Tables a LUT does not use are the
    // identity tables, as in production.
    CubeLutGpuBindingState LutBinding(RigLut which, float& intensity) const;

    IDevice* m_Device = nullptr;
    ShaderMeta m_Meta{};
    PushConstantRangeMeta m_Pcr{};
    PipelineHandle m_Pipeline = INVALID_HANDLE;
    TextureHandle m_Src{}, m_Dst{};
    BufferHandle m_Upload{}, m_Readback{}, m_Exposure{}, m_Aces2Tables{};
    SamplerHandle m_Sampler{}, m_LutSampler{};
    DescriptorSetHandle m_DsTex{}, m_DsSampler{};
    CubeLutGpuTextures m_IdentityLut{}, m_HalfLut{}, m_SquareLut{};
    uint32_t m_Lut3dBinding = 0, m_Lut1dBinding = 0;
    uint32_t m_TexSet = 0, m_SamplerSet = 0, m_PcRangeId = 0;
    ResourceState m_SrcState = ResourceState::Undefined;
    ResourceState m_DstState = ResourceState::Undefined;
};

// The fixture of a suite that draws through the rig: it builds the rig once per suite and fails when
// the shader, the reflection or the pipeline is broken. It skips only on a machine with no Vulkan
// device, because a suite that reports PASSED without running is the failure it guards against.
class TonemapRigTest : public ::testing::Test
{
  protected:
    static void SetUpTestSuite();
    static void TearDownTestSuite();
    void SetUp() override;

    static TonemapRig& Rig();
};

} // namespace GameEngine::Rendering::TonemapShaderRigTesting
