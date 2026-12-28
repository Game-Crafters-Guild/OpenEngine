#include "TerrainECS/GrassWindVolumeRing.h"

#include "Rendering/Core/Device.h"
#include "Wind/WindQuery.h"

#include <cstring>
#include <iterator>

namespace GameEngine
{
namespace
{

Rendering::BufferHandle CreateUploadStorageBuffer(Rendering::IDevice& device, uint32 recordCount,
                                                  const char* debugName)
{
    Rendering::BufferDesc desc{};
    desc.size = static_cast<size_t>(recordCount) * sizeof(Rendering::WindVolumeGPU);
    desc.usage = static_cast<uint32>(Rendering::BufferUsage::Storage);
    desc.memoryUsage = Rendering::BufferMemoryUsage::Upload;
    desc.persistent = true;
    desc.debugName = debugName;
    return device.CreateBuffer(desc);
}

} // namespace

GrassSceneWind GrassSceneWind::FromQuery(const Wind::WindQuery& query)
{
    GrassSceneWind wind;
    const auto travel = query.GustTravel();
    wind.TravelX = travel.x;
    wind.TravelZ = travel.y;
    wind.Gustiness = query.Settings().Gustiness;
    wind.GustScale = 1.0f / query.Settings().GustSizeMeters;
    wind.Seed = query.Settings().GustSeed;
    wind.LayerCount = query.Settings().LayerCount;
    const auto profile = query.HeightProfile();
    static_assert(std::size(wind.Profile) == Wind::kMaxWindLayers + 1);
    for (uint32 index = 0; index <= wind.LayerCount; ++index)
    {
        const auto velocity = profile[index].Velocity();
        wind.Profile[index] = Mathematics::Vector4(velocity.x, velocity.y, profile[index].HeightMeters, profile[index].VerticalSpeed);
    }
    const auto& frame = query.Frame();
    if (frame.IsPlanet())
    {
        const auto center = frame.PlanetCenter() - Mathematics::WorldPosition{};
        wind.Planet = Mathematics::Vector4(center, static_cast<float32>(frame.PlanetRadiusMeters()));
    }
    return wind;
}

void GrassWindVolumeRing::EnsureZeroRecord(Rendering::IDevice& device)
{
    if (m_ZeroRecord.IsValid())
        return;
    m_ZeroRecord = CreateUploadStorageBuffer(device, 1u, "TerrainGrass_WindVolumesNone");
    if (!m_ZeroRecord.IsValid())
        return;
    if (void* mapped = device.MapBuffer(m_ZeroRecord))
    {
        const Rendering::WindVolumeGPU empty{};
        std::memcpy(mapped, &empty, sizeof(empty));
        device.UnmapBuffer(m_ZeroRecord);
    }
}

void GrassWindVolumeRing::Initialize(Rendering::IDevice& device)
{
    EnsureZeroRecord(device);
}

void GrassWindVolumeRing::Upload(Rendering::IDevice& device, uint32 slot,
                                 const Rendering::WindVolumeGPU* volumes, uint32 count, GrassSceneWind wind)
{
    EnsureZeroRecord(device);

    Element& element = m_Elements[slot % kSlots];
    // Reset first so a failed upload publishes "no volumes" rather than last frame's count
    // against whatever bytes the buffer holds.
    element.Count = 0;
    element.Wind = wind;

    // With no local volumes the slot can bind the shared zero record. Retain
    // its upload buffer for a later frame without mapping or clearing it.
    if (!volumes || count == 0u)
        return;
    if (count > element.Capacity || !element.Buffer.IsValid())
    {
        // The device defers the destroy past the frames in flight.
        if (element.Buffer.IsValid())
            device.DestroyBuffer(element.Buffer);
        element.Buffer = CreateUploadStorageBuffer(device, count, "TerrainGrass_WindVolumes");
        element.Capacity = element.Buffer.IsValid() ? count : 0u;
    }
    if (!element.Buffer.IsValid())
        return;

    void* mapped = device.MapBuffer(element.Buffer);
    if (!mapped)
    {
        // Buffer(slot) answers with the zero record until a later upload succeeds.
        device.DestroyBuffer(element.Buffer);
        element.Buffer = {};
        element.Capacity = 0;
        return;
    }
    std::memcpy(mapped, volumes, static_cast<size_t>(count) * sizeof(Rendering::WindVolumeGPU));
    device.UnmapBuffer(element.Buffer);
    element.Count = count;
}

Rendering::BufferHandle GrassWindVolumeRing::Buffer(uint32 slot) const
{
    const Element& element = m_Elements[slot % kSlots];
    return element.Count > 0 ? element.Buffer : m_ZeroRecord;
}

void GrassWindVolumeRing::Destroy(Rendering::IDevice& device)
{
    for (Element& element : m_Elements)
    {
        if (element.Buffer.IsValid())
            device.DestroyBuffer(element.Buffer);
        element = {};
    }
    if (m_ZeroRecord.IsValid())
        device.DestroyBuffer(m_ZeroRecord);
    m_ZeroRecord = {};
}

void GrassWindVolumeRing::ForgetAfterDeviceRebuild()
{
    for (Element& element : m_Elements)
        element = {};
    m_ZeroRecord = {};
}

} // namespace GameEngine
