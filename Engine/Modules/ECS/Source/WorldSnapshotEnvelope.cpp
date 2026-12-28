#include "WorldSnapshotEnvelope.h"

#include "ECS/Component/SnapshotComponents.h"
#include "Types/LittleEndianReader.h"

#include <cstddef>

namespace GameEngine::ECS
{
namespace
{
// Points `range` at the next bytes, whose count stands before them.
bool ReadRange(LittleEndianReader& reader, std::span<const std::uint8_t>& range)
{
    std::uint32_t size = 0;
    const std::uint8_t* bytes = nullptr;
    if (!reader.Read(size) || !reader.Take(size, bytes))
        return false;
    range = {bytes, size};
    return true;
}

struct SlotComponent
{
    ComponentTypeId TypeId = 0;
    std::span<const std::uint8_t> Bytes;
};

// Reads the components in the data of the living entity `entity`. False when the data is damaged.
bool ReadSlotComponents(std::span<const std::uint8_t> data, EntityHandle entity, std::vector<SlotComponent>& components)
{
    components.clear();
    LittleEndianReader reader(data);
    EntityVersion version = 0;
    std::uint32_t count = 0;
    if (!reader.Read(version) || !reader.Read(count) || version != entity.Version || !entity.IsValid())
        return false;
    for (std::uint32_t index = 0; index < count; ++index)
    {
        SlotComponent component;
        if (!reader.Read(component.TypeId) || !ReadRange(reader, component.Bytes))
            return false;
        components.push_back(component);
    }
    return reader.AtEnd();
}
} // namespace

bool ReadWorldSnapshotEnvelope(std::span<const std::uint8_t> snapshot, WorldSnapshotEnvelope& envelope)
{
    LittleEndianReader reader(snapshot);
    std::uint32_t magic = 0;
    std::uint32_t formatVersion = 0;
    std::uint32_t slotCount = 0;
    std::uint32_t freeCount = 0;
    if (!reader.Read(magic) || magic != kWorldSnapshotMagic || !reader.Read(formatVersion) ||
        formatVersion != kWorldSnapshotVersion || !reader.Read(slotCount) || !reader.Read(freeCount) ||
        !reader.Read(envelope.WorldId) || !reader.Read(envelope.HandleEpoch) || !reader.Read(envelope.LayoutRevision) ||
        freeCount > slotCount ||
        std::uint64_t{slotCount} * (sizeof(EntityVersion) + sizeof(std::uint32_t)) +
                std::uint64_t{freeCount} * sizeof(EntityIndex) > snapshot.size() - reader.Offset())
        return false;

    envelope.Slots.reserve(slotCount);
    std::vector<SlotComponent> components;
    for (std::uint32_t index = 0; index < slotCount; ++index)
    {
        WorldSnapshotEnvelope::Slot slot;
        if (!reader.Read(slot.Version) || slot.Version > kMaxEntityVersion || !ReadRange(reader, slot.Data))
            return false;
        if (!slot.Data.empty())
        {
            if (!ReadSlotComponents(slot.Data, EntityHandle(index, slot.Version), components))
                return false;
            ++envelope.AliveCount;
        }
        envelope.Slots.push_back(slot);
    }
    envelope.FreeIndices.reserve(freeCount);
    envelope.IsFree.assign(slotCount, false);
    for (std::uint32_t read = 0; read < freeCount; ++read)
    {
        EntityIndex index = 0;
        if (!reader.Read(index) || index >= slotCount || !envelope.Slots[index].Data.empty() || envelope.IsFree[index])
            return false;
        envelope.IsFree[index] = true;
        envelope.FreeIndices.push_back(index);
    }
    envelope.KeptSceneData = snapshot.subspan(reader.Offset());
    return true;
}

std::vector<SnapshotComponent> FindSnapshotComponents(std::span<std::uint8_t> snapshot, ComponentTypeId typeId)
{
    WorldSnapshotEnvelope envelope;
    if (!ReadWorldSnapshotEnvelope(snapshot, envelope))
        return {};
    std::vector<SnapshotComponent> found;
    std::vector<SlotComponent> components;
    for (std::size_t index = 0; index < envelope.Slots.size(); ++index)
    {
        const WorldSnapshotEnvelope::Slot& slot = envelope.Slots[index];
        const EntityHandle entity(static_cast<EntityIndex>(index), slot.Version);
        if (slot.Data.empty() || !ReadSlotComponents(slot.Data, entity, components))
            continue;
        for (const SlotComponent& component : components)
        {
            if (component.TypeId != typeId)
                continue;
            const auto offset = static_cast<std::size_t>(component.Bytes.data() - snapshot.data());
            found.push_back({entity, snapshot.subspan(offset, component.Bytes.size())});
        }
    }
    return found;
}
} // namespace GameEngine::ECS
