#pragma once

#include "Rendering/Core/Device.h"
#include "Rendering/Core/Handle.h"
#include "Rendering/Core/WindVolumeGPU.h"
#include "Types/Types.h"

namespace GameEngine::Rendering
{
class IDevice;
}

namespace GameEngine
{

/// Per-slot SSBO ring of the wind volumes the terrain grass shaders sample.
///
/// Elements are addressed by the terrain-params slot the volumes were extracted
/// with, so a draw binds the volumes that match its params. A slot's buffer is
/// only rewritten when that slot comes around again, kSlots extraction frames
/// later, which is what makes the persistently mapped upload memory safe with
/// frames in flight. Upload runs in the application UPDATE phase, so kSlots must
/// EXCEED the device's pacing rather than match it — see
/// FrameBufferAllocator::BeginFrame for the rule.
///
/// Every slot binds a buffer: its own upload, or the shared zero record (count 0) that Initialize creates.
///
/// Threading: Initialize runs at feature start and device rebuild, Upload on the extraction tick;
/// render features read Buffer and Count after the extraction workers join.
class GrassWindVolumeRing
{
public:
    // Deepest pacing any backend reports, plus the update-phase slot. Sized from the
    // bound rather than from the pacing every current backend happens to use.
    static constexpr uint32 kSlots =
        GameEngine::Rendering::IDevice::kMaxSupportedFramesInFlight + 1u;

    // Creates the shared zero-record buffer so Buffer(slot) is valid on a live device
    // before any upload runs.
    void Initialize(Rendering::IDevice& device);
    void Upload(Rendering::IDevice& device, uint32 slot,
                const Rendering::WindVolumeGPU* volumes, uint32 count);
    void Destroy(Rendering::IDevice& device);
    // After an in-place device rebuild: the buffers died with the old device. Forgets them
    // without destroying them; the caller then calls Initialize to recreate the zero record.
    void ForgetAfterDeviceRebuild();

    /// Valid after Initialize on a live device; returns the slot's uploaded buffer or
    /// the shared zero-record buffer. The descriptor range is Count * sizeof(WindVolumeGPU),
    /// at least one record.
    Rendering::BufferHandle Buffer(uint32 slot) const;
    uint32 Count(uint32 slot) const { return m_Elements[slot % kSlots].Count; }

private:
    struct Element
    {
        Rendering::BufferHandle Buffer{};
        uint32 Capacity = 0;
        uint32 Count = 0;
    };

    void EnsureZeroRecord(Rendering::IDevice& device);

    Element m_Elements[kSlots]{};
    Rendering::BufferHandle m_ZeroRecord{};
};

} // namespace GameEngine
