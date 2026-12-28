#include "KeptSceneDataSnapshot.h"

#include "ECS/Component/StoredComponentBytes.h"
#include "ECS/Entity.h"
#include "ECS/UnresolvedComponentStore.h"
#include "Types/LittleEndianReader.h"
#include "Types/LittleEndianWriter.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <type_traits>
#include <utility>

namespace GameEngine::ECS
{
namespace
{
using NamedEntityList = std::vector<std::pair<std::string, EntityHandle>>;

void WriteCount(std::vector<std::uint8_t>& section, std::size_t count)
{
    LittleEndianWriter(section).Write<std::uint32_t>(static_cast<std::uint32_t>(count));
}

void WriteEntity(std::vector<std::uint8_t>& section, EntityHandle entity)
{
    LittleEndianWriter(section).Write<std::uint64_t>(entity.Bits());
}

// A string or a run of bytes: its length, then its content.
template <typename Run>
void WriteRun(std::vector<std::uint8_t>& section, const Run& run)
{
    WriteCount(section, run.size());
    section.insert(section.end(), run.begin(), run.end());
}

void WriteNamedEntities(std::vector<std::uint8_t>& section, const NamedEntityList& namedEntities)
{
    WriteCount(section, namedEntities.size());
    for (const auto& [id, entity] : namedEntities)
    {
        WriteRun(section, id);
        WriteEntity(section, entity);
    }
}

bool ReadEntity(LittleEndianReader& reader, EntityHandle& entity)
{
    std::uint64_t bits = 0;
    if (!reader.Read(bits))
        return false;
    entity = EntityHandle::FromBits(bits);
    return true;
}

template <typename Run>
bool ReadRun(LittleEndianReader& reader, Run& run)
{
    std::uint32_t length = 0;
    const std::uint8_t* bytes = nullptr;
    if (!reader.Read(length) || !reader.Take(length, bytes))
        return false;
    run.assign(bytes, bytes + length);
    return true;
}

bool ReadNamedEntities(LittleEndianReader& reader, NamedEntityList& namedEntities)
{
    std::uint32_t count = 0;
    if (!reader.Read(count))
        return false;
    for (std::uint32_t index = 0; index < count; ++index)
    {
        auto& [id, entity] = namedEntities.emplace_back();
        if (!ReadRun(reader, id) || !ReadEntity(reader, entity))
            return false;
    }
    return true;
}

// The entries of `table` by key: two snapshots of one state must have equal bytes.
template <typename Table>
std::vector<const typename Table::value_type*> InOrder(const Table& table)
{
    std::vector<const typename Table::value_type*> entries;
    entries.reserve(table.size());
    for (const auto& entry : table)
        entries.push_back(&entry);
    std::sort(entries.begin(), entries.end(),
              [](const auto* a, const auto* b)
              {
                  if constexpr (std::is_same_v<typename Table::key_type, EntityHandle>)
                      return a->first.Bits() < b->first.Bits();
                  else
                      return a->first < b->first;
              });
    return entries;
}

void WriteComponent(std::vector<std::uint8_t>& section, const PreservedComponent& component)
{
    WriteRun(section, component.Name);
    WriteCount(section, component.Props.size());
    for (const auto& [name, value] : component.Props)
    {
        WriteRun(section, name);
        WriteRun(section, value);
    }
    WriteNamedEntities(section, component.NamedEntities);
}

bool ReadComponent(LittleEndianReader& reader, PreservedComponent& component)
{
    std::uint32_t propCount = 0;
    if (!ReadRun(reader, component.Name) || !reader.Read(propCount))
        return false;
    for (std::uint32_t index = 0; index < propCount; ++index)
    {
        auto& [name, value] = component.Props.emplace_back();
        if (!ReadRun(reader, name) || !ReadRun(reader, value))
            return false;
    }
    return ReadNamedEntities(reader, component.NamedEntities);
}

void WriteLine(std::vector<std::uint8_t>& section, const PreservedField& line, bool wasReplaced)
{
    LittleEndianWriter writer(section);
    writer.Write<std::uint64_t>(line.TypeId);
    writer.Write<std::uint32_t>(line.FieldSize);
    writer.Write<std::uint8_t>(line.AwaitsField ? 1 : 0);
    writer.Write<std::uint8_t>(wasReplaced ? 1 : 0);
    WriteRun(section, line.Component);
    WriteRun(section, line.Field);
    WriteRun(section, line.RawText);
    WriteRun(section, line.FallbackBytes);
    WriteRun(section, line.FallbackText);
    WriteNamedEntities(section, line.NamedEntities);
}

bool ReadLine(LittleEndianReader& reader, PreservedField& line)
{
    std::uint8_t awaitsField = 0;
    std::uint8_t wasReplaced = 0;
    if (!reader.Read(line.TypeId) || !reader.Read(line.FieldSize) || !reader.Read(awaitsField) ||
        !reader.Read(wasReplaced) || !ReadRun(reader, line.Component) || !ReadRun(reader, line.Field) ||
        !ReadRun(reader, line.RawText) || !ReadRun(reader, line.FallbackBytes) || !ReadRun(reader, line.FallbackText))
        return false;
    line.AwaitsField = awaitsField != 0;
    line.WasReplaced = wasReplaced != 0;
    return ReadNamedEntities(reader, line.NamedEntities);
}

bool HoldsComponentNamed(const std::vector<PreservedComponent>& components, const std::string& name)
{
    return std::any_of(components.begin(), components.end(),
                       [&name](const PreservedComponent& component) { return component.Name == name; });
}
} // namespace

void WriteKeptLines(std::vector<std::uint8_t>& out, std::span<const PreservedField> lines)
{
    WriteCount(out, lines.size());
    for (const PreservedField& line : lines)
        WriteLine(out, line, line.WasReplaced);
}

bool ReadKeptLines(std::span<const std::uint8_t>& bytes, std::vector<PreservedField>& lines)
{
    LittleEndianReader reader(bytes);
    std::uint32_t count = 0;
    if (!reader.Read(count))
        return false;
    for (std::uint32_t index = 0; index < count; ++index)
        if (!ReadLine(reader, lines.emplace_back()))
            return false;
    bytes = bytes.subspan(reader.Offset());
    return true;
}

std::vector<std::uint8_t> StoreKeptSceneData(const World& world)
{
    static const UnresolvedComponentStore s_Empty;
    const UnresolvedComponentStore* kept = world.TryGetUnresolvedComponents();
    const UnresolvedComponentStore& store = kept ? *kept : s_Empty;
    std::vector<std::pair<EntityHandle, const PreservedComponent*>> components;
    for (const auto* entry : InOrder(store.Map()))
    {
        for (const PreservedComponent& component : entry->second)
            components.emplace_back(entry->first, &component);
    }
    std::vector<std::pair<EntityHandle, const PreservedField*>> lines;
    for (const auto* entry : InOrder(store.FieldMap()))
    {
        for (const PreservedField& line : entry->second)
            lines.emplace_back(entry->first, &line);
    }

    std::vector<std::uint8_t> section;
    WriteCount(section, components.size());
    for (const auto& [entity, component] : components)
    {
        WriteEntity(section, entity);
        WriteComponent(section, *component);
    }
    WriteCount(section, lines.size());
    for (const auto& [entity, line] : lines)
    {
        WriteEntity(section, entity);
        // The bytes of a deleted entity are with its undo step: nothing here can tell that a write replaced the line.
        WriteLine(section, *line, world.IsValid(entity) && IsPreservedFieldSuperseded(world, entity, *line));
    }
    WriteCount(section, store.ReferencePaths().size());
    for (const auto* entry : InOrder(store.ReferencePaths()))
    {
        WriteRun(section, entry->first);
        WriteRun(section, entry->second);
    }
    return section;
}

bool ReadKeptSceneData(std::span<const std::uint8_t> section, UnresolvedComponentStore& stored)
{
    LittleEndianReader reader(section);
    EntityHandle entity;
    std::uint32_t count = 0;
    if (!reader.Read(count))
        return false;
    for (std::uint32_t index = 0; index < count; ++index)
    {
        PreservedComponent component;
        if (!ReadEntity(reader, entity) || !ReadComponent(reader, component))
            return false;
        stored.Add(entity, std::move(component));
    }
    if (!reader.Read(count))
        return false;
    for (std::uint32_t index = 0; index < count; ++index)
    {
        PreservedField line;
        if (!ReadEntity(reader, entity) || !ReadLine(reader, line))
            return false;
        stored.AddField(entity, std::move(line));
    }
    if (!reader.Read(count))
        return false;
    for (std::uint32_t index = 0; index < count; ++index)
    {
        std::string guid;
        std::string path;
        if (!ReadRun(reader, guid) || !ReadRun(reader, path))
            return false;
        stored.NoteUnresolvedReference(std::move(guid), path);
    }
    return reader.AtEnd();
}

void RestoreKeptSceneData(World& world, ComponentLayoutRevision revision, const UnresolvedComponentStore& stored)
{
    if (stored.Empty() && stored.FieldsEmpty() && stored.ReferencePaths().empty())
        return;
    UnresolvedComponentStore& store = world.GetUnresolvedComponents();
    for (const auto& [guid, path] : stored.ReferencePaths())
        store.NoteUnresolvedReference(guid, path);
    for (const auto& [entity, components] : stored.Map())
    {
        std::vector<PreservedComponent>& present = store.Map()[entity];
        std::erase_if(present, [&held = components](const PreservedComponent& component)
                      { return HoldsComponentNamed(held, component.Name); });
        present.insert(present.end(), components.begin(), components.end());
    }
    for (const auto& [entity, lines] : stored.FieldMap())
    {
        for (const PreservedField& line : lines)
            RestoreKeptLine(world, entity, revision, line);
    }
}
} // namespace GameEngine::ECS
