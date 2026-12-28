#include "Engine/Rendering/IrradianceReadbackFeature.h"

#include "Components/Rendering/LightPhotometry.h"
#include "Engine/Rendering/IEnvironmentSource.h" // complete type for ImageBasedLightingFeature's unique_ptr
#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Mathematics/CubeFaces.h"
#include "Mathematics/HalfFloat.h"
#include "Mathematics/Vector3.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/PassPhase.h"
#include "Types/ColorUtils.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>

namespace GameEngine::Engine::Renderer
{

namespace
{
constexpr uint32_t kChannels = 4;
constexpr uint32_t kTexelBytes = kChannels * sizeof(uint16_t);

Rendering::BufferDesc ReadbackSlotDesc()
{
    Rendering::BufferDesc bd{};
    bd.size = IrradianceReadbackFeature::kSlotBytes;
    bd.usage = static_cast<uint32_t>(Rendering::BufferUsage::TransferDst);
    bd.memoryUsage = Rendering::BufferMemoryUsage::Readback;
    bd.flags = Rendering::BufferCreateFlags::PersistentlyMapped;
    bd.debugName = "IblIrradiance.Readback";
    return bd;
}

// The cube stores E / pi in the scene-linear unit: sky_diffuse_convolve.comp averages
// cosine-sampled radiance, and with the pdf cos(theta) / pi that mean is the estimator of E / pi.
// So E = pi x the texel's luminance in scene-linear units, which LightPhotometry turns into lux
// (1.0 scene-linear = 203 nits).
float IrradianceTexelToLux(const float linearRgb[3])
{
    const float unitless = std::numbers::pi_v<float> * ColorUtils::LinearRec709Luminance({linearRgb[0], linearRgb[1], linearRgb[2]});
    return Components::UnitlessToLightIntensity(unitless, Components::LightUnit::Lux);
}

// Mean of the copied texels' RGB, decoded from RGBA16F rows kRowPitchBytes apart.
void MeanTexelRgb(const uint8_t* slot, float outRgb[3])
{
    outRgb[0] = outRgb[1] = outRgb[2] = 0.0f;
    for (uint32_t y = 0; y < IrradianceReadbackFeature::kTexelSpan; ++y)
    {
        for (uint32_t x = 0; x < IrradianceReadbackFeature::kTexelSpan; ++x)
        {
            uint16_t texel[kChannels];
            std::memcpy(texel, slot + y * IrradianceReadbackFeature::kRowPitchBytes + x * kTexelBytes,
                        kTexelBytes);
            for (uint32_t c = 0; c < 3; ++c)
                outRgb[c] += Mathematics::HalfToFloat(texel[c]);
        }
    }
    constexpr float kTexelCount =
        static_cast<float>(IrradianceReadbackFeature::kTexelSpan * IrradianceReadbackFeature::kTexelSpan);
    for (uint32_t c = 0; c < 3; ++c)
        outRgb[c] /= kTexelCount;
}

// The first texel, on one axis of a face `cubeSize` texels wide, of the block that straddles the face
// coordinate `coordinate` (0 to 1). Near an edge the block stays inside the face, so its center is then
// up to one texel from the coordinate; the irradiance changes little over one texel.
uint32_t BlockOrigin(float coordinate, uint32_t cubeSize)
{
    const float center = std::round(coordinate * static_cast<float>(cubeSize));
    const float origin = center - static_cast<float>(IrradianceReadbackFeature::kTexelSpan / 2u);
    return static_cast<uint32_t>(std::clamp(origin, 0.0f, static_cast<float>(cubeSize - IrradianceReadbackFeature::kTexelSpan)));
}
} // namespace

IrradianceReadbackFeature::IrradianceReadbackFeature() = default;

IrradianceReadbackFeature::~IrradianceReadbackFeature()
{
    m_Ring.Destroy(m_Device);
}

void IrradianceReadbackFeature::DeclareRestingCopy(Rendering::IDevice& device,
                                                  Rendering::RenderGraph::RGFrame& frame,
                                                  const ImageBasedLightingFeature& ibl)
{
    if (!m_NeedsCopyWithoutBake || ibl.GetLastBakedDigest() == 0)
        return;
    const Rendering::RenderGraph::RGTexture restingCube = frame.ImportExternalTexture(
        "IBL_Irradiance", ibl.GetIrradianceCube(), Rendering::ResourceState::ShaderResource,
        Rendering::TextureFormat::R16G16B16A16_FLOAT, 1, ImageBasedLightingFeature::kNumCaptureFaces);
    DeclareCopy(device, frame, restingCube, ImageBasedLightingFeature::kIrradianceSize, ibl.GetSkyBakeEyeUp(),
                ibl.GetLastBakedDigest(), /*due=*/true);
}

void IrradianceReadbackFeature::DeclareCopy(Rendering::IDevice& device,
                                               Rendering::RenderGraph::RGFrame& frame,
                                               Rendering::RenderGraph::RGTexture irradianceCube,
                                               uint32_t cubeSize, const Mathematics::Vector3& up,
                                               uint64_t bakeDigest, bool due)
{
    namespace RG = Rendering::RenderGraph;
    m_Device = &device;
    if (!m_Ring.IsInitialized() &&
        !m_Ring.Init(&device, ReadbackSlotDesc(), std::max(1u, device.GetFramesInFlight()) + 2u))
        return;
    const Rendering::BufferHandle slot = due ? m_Ring.BeginWrite(frame, SlotTag{bakeDigest})
                                             : Rendering::BufferHandle{};
    const bool copies = slot.IsValid();
    if (copies)
        m_NeedsCopyWithoutBake = false;

    // The block straddles the up on the face that holds it, so its mean stands for the up to second
    // order. On a flat planet the up is +Y: the center of the +Y face.
    const Mathematics::CubeMapCoordinate at = Mathematics::CubeMapCoordinateOf(up);
    const uint32_t face = at.Face;
    const uint32_t originX = BlockOrigin(at.S, cubeSize);
    const uint32_t originY = BlockOrigin(at.T, cubeSize);
    // The pass reads mip 0 of every face, so its declaration does not change with the up.
    RG::RGRange cubeMip0 = RG::RGRange::All();
    cubeMip0.BaseMip = 0;
    cubeMip0.MipCount = 1;
    frame.AddPass(
        "IBLGen.IrradianceReadback", Rendering::PassPhase::kEarlySetup,
        [irradianceCube, cubeMip0, copies](RG::RGPassBuilder& p)
        {
            if (!copies)
                p.Idle();
            p.Read(irradianceCube, RG::RGTextureRead::CopySrc, cubeMip0);
            p.PreventCulling();
        },
        [irradianceCube, slot, face, originX, originY](RG::RGContext& ctx)
        {
            const Rendering::TextureHandle cube = ctx.GetTexture(irradianceCube);
            if (!cube.IsValid() || !ctx.Cmd)
                return;
            ctx.Cmd->CopyTextureSubresourceToBuffer(cube, 0, face, slot, kTexelSpan, kTexelSpan, originX, originY, 0,
                                                    kRowPitchBytes);
        });
    // The cube's importers claim ShaderResource at rest; the copy leaves it a transfer source.
    frame.MarkOutput(irradianceCube, RG::RGImageLayout::ShaderReadOnly);
}

void IrradianceReadbackFeature::OnFrameSubmittedRG(Rendering::RenderGraph::RGFrame& frame,
                                                      const Rendering::IDevice::GpuSyncToken& token)
{
    m_Ring.OnFrameSubmitted(frame, token);
}

void IrradianceReadbackFeature::OnFrameStreamRetiredRG(Rendering::RenderGraph::RGFrame& frame)
{
    m_Ring.OnFrameStreamRetired(frame);
}

void IrradianceReadbackFeature::OnDeviceRebuilt(Rendering::IDevice* device)
{
    if (!device)
        return;
    // Handle destroys on the dead device are generational no-ops; the ring re-creates on the
    // next copy. The last reading survives until a new one lands.
    m_Ring.Destroy(device);
    m_Device = device;
    m_NeedsCopyWithoutBake = true;
}

bool IrradianceReadbackFeature::TryGetUpIrradianceLux(float& outLux, uint64_t* outBakeDigest)
{
    SlotTag tag{};
    if (m_Device)
    {
        if (const void* mapped = m_Ring.MapNewestReady(m_Device, &tag))
        {
            float rgb[3];
            MeanTexelRgb(static_cast<const uint8_t*>(mapped), rgb);
            m_Ring.Unmap(m_Device);
            const float lux = IrradianceTexelToLux(rgb);
            if (std::isfinite(lux) && lux >= 0.0f)
            {
                m_LastLux = lux;
                m_LastBakeDigest = tag.BakeDigest;
                m_HasReading = true;
            }
        }
    }
    if (!m_HasReading)
        return false;
    outLux = m_LastLux;
    if (outBakeDigest)
        *outBakeDigest = m_LastBakeDigest;
    return true;
}

} // namespace GameEngine::Engine::Renderer
