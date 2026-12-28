#pragma once

#include "Mathematics/Vector4.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Handle.h"
#include "Rendering/Core/WindVolumeGPU.h"
#include "Types/Types.h"

namespace GameEngine::Rendering
{
class IDevice;
}

namespace GameEngine::Wind
{
class WindQuery;
}

namespace GameEngine
{

/// The largest gap, in extraction frames, from a view's frame back to its previous rendered frame at which the
/// terrain params ring and the wind volume ring still hold the element of that previous frame. A view that renders
/// at a quarter of the update rate keeps it; a larger gap refuses the previous element.
inline constexpr uint32 kTerrainParamsMaxPreviousFrameGap = 4u;

/// The gust field extracted with a terrain table. Zero scale starts from calm
/// before applying overlays. Travel is the distance the air has moved in gust sizes.
struct GrassSceneWind
{
    float32 TravelX = 0.0f;
    float32 TravelZ = 0.0f;
    float32 Gustiness = 0.0f;
    float32 GustScale = 0.0f;
    float32 Seed = 0.0f;
    uint32 LayerCount = 0;
    float32 Padding0 = 0.0f;
    float32 Padding1 = 0.0f;
    Mathematics::Vector4 Profile[5]{}; // X and Z velocity, height, vertical velocity. Includes the ground entry.
    Mathematics::Vector4 Planet{0.0f, 0.0f, 0.0f, -1.0f}; // center in the root frame, radius. Negative for flat.

    static GrassSceneWind FromQuery(const Wind::WindQuery& query);
};

/// Per-slot SSBO ring of the wind volumes the terrain grass shaders sample.
///
/// Elements are addressed by the terrain-params slot the volumes were extracted
/// with, so a draw binds the volumes that match its params. A slot's buffer is
/// only rewritten when that slot comes around again, kSlots extraction frames
/// later, which is what makes the persistently mapped upload memory safe with
/// frames in flight. Upload runs in the application UPDATE phase, so kSlots must
/// EXCEED the device's pacing rather than match it — see
/// FrameBufferAllocator::BeginFrame for the rule. A view also reads the slot of its
/// previous rendered frame, up to kTerrainParamsMaxPreviousFrameGap frames back, so
/// the ring holds that many slots more.
///
/// Every slot binds a buffer: its own upload, or the shared zero record (count 0) that Initialize creates.
///
/// Threading: Initialize runs at feature start and device rebuild, Upload on the extraction tick;
/// render features read the slot after the extraction workers join.
class GrassWindVolumeRing
{
public:
    // Deepest pacing any backend reports, plus the update-phase slot, plus the previous-frame gap.
    // Sized from the bound rather than from the pacing every current backend happens to use.
    static constexpr uint32 kSlots =
        GameEngine::Rendering::IDevice::kMaxSupportedFramesInFlight + 1u + kTerrainParamsMaxPreviousFrameGap;

    // Creates the shared zero-record buffer so Buffer(slot) is valid on a live device
    // before any upload runs.
    void Initialize(Rendering::IDevice& device);
    void Upload(Rendering::IDevice& device, uint32 slot,
                const Rendering::WindVolumeGPU* volumes, uint32 count, GrassSceneWind wind);
    void Destroy(Rendering::IDevice& device);
    // After an in-place device rebuild: the buffers died with the old device. Forgets them
    // without destroying them; the caller then calls Initialize to recreate the zero record.
    void ForgetAfterDeviceRebuild();

    /// Valid after Initialize on a live device; returns the slot's uploaded buffer or
    /// the shared zero-record buffer. The descriptor range is Count * sizeof(WindVolumeGPU),
    /// at least one record.
    Rendering::BufferHandle Buffer(uint32 slot) const;
    GrassSceneWind SceneWind(uint32 slot) const { return m_Elements[slot % kSlots].Wind; }
    uint32 Count(uint32 slot) const { return m_Elements[slot % kSlots].Count; }

private:
    struct Element
    {
        Rendering::BufferHandle Buffer{};
        uint32 Capacity = 0;
        uint32 Count = 0;
        GrassSceneWind Wind{};
    };

    void EnsureZeroRecord(Rendering::IDevice& device);

    Element m_Elements[kSlots]{};
    Rendering::BufferHandle m_ZeroRecord{};
};

} // namespace GameEngine
