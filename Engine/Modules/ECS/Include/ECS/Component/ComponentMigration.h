#pragma once

// Component schema migration across a native hot-reload.
//
// When a user edits a component struct (adds/removes/reorders a field) that is already
// placed on entities, the next reload changes the component's byte layout. ComponentLayoutChange
// captures the old + new field tables, sizes, and the new default bytes; World::MigrateComponentLayout
// re-packs every existing instance — preserving same-named fields and defaulting new ones — and
// resizes the archetype columns so the recorded size and the storage stride agree again.

#include "ECS/Reflection.h"  // FieldInfo

#include <cstdint>
#include <vector>

namespace GameEngine {
namespace ECS {

// Mirror of ECS.h's alias (kept here so this stays a light header).
using ComponentTypeId = std::uint64_t;

// The field table of a struct that an array field names (FieldInfo::ElementStruct).
struct StructTable
{
    ComponentTypeId Struct = 0;
    std::vector<FieldInfo> Fields;
    std::uint32_t Stride = 0;
};

// A component whose byte layout changed across a reload.
struct ComponentLayoutChange
{
    ComponentTypeId Id = 0;
    std::vector<FieldInfo> OldFields; // field table before the reload (string views into the old DLL)
    std::size_t OldSize = 0;          // sizeof before the reload
    std::vector<FieldInfo> NewFields; // field table after the reload
    std::size_t NewSize = 0;          // sizeof after the reload (== NewDefaults.size())
    std::vector<std::uint8_t> NewDefaults; // default-constructed bytes at the new size
    std::vector<StructTable> OldStructs;   // the structs in the array fields of OldFields, before the reload
    std::vector<std::uint8_t> OldDefaults; // default bytes before the reload; empty when the caller does not know them
};

// One field carried across the layout change: copy [SrcOffset, +Size) of the old bytes
// into [DstOffset) of the new bytes.
struct FieldByteMove
{
    std::uint32_t SrcOffset;
    std::uint32_t DstOffset;
    std::uint32_t Size;
};

// Whether a layout change copies the bytes of `oldField` to `newField`: Name, Type and Size all match. A rename or
// retype drops the old bytes, never a raw byte copy at a mismatched offset.
inline bool CarriesBytes(const FieldInfo& oldField, const FieldInfo& newField)
{
    return oldField.Name == newField.Name && oldField.Type == newField.Type && oldField.Size == newField.Size;
}

// Build the preserve-by-name remap of the fields that CarriesBytes pairs. Fields only in newFields keep their
// default; fields only in oldFields are dropped.
inline std::vector<FieldByteMove> BuildFieldRemap(const std::vector<FieldInfo>& oldFields,
                                                  const std::vector<FieldInfo>& newFields)
{
    std::vector<FieldByteMove> moves;
    moves.reserve(newFields.size());
    for (const auto& nf : newFields)
    {
        for (const auto& of : oldFields)
        {
            if (CarriesBytes(of, nf))
            {
                moves.push_back({of.Offset, nf.Offset, nf.Size});
                break;
            }
        }
    }
    return moves;
}

// True if the component's storage layout changed across a reload and existing instances must
// be migrated: a different total size, or any field added / removed / moved / retyped. Used to
// skip the (archetype-churning) migration when a reload left a component's layout untouched.
inline bool LayoutsDiffer(const std::vector<FieldInfo>& oldFields, std::size_t oldSize,
                          const std::vector<FieldInfo>& newFields, std::size_t newSize)
{
    if (oldSize != newSize || oldFields.size() != newFields.size())
        return true;
    for (const auto& nf : newFields)
    {
        bool matched = false;
        for (const auto& of : oldFields)
        {
            if (of.Name == nf.Name)
            {
                if (of.Offset != nf.Offset || of.Size != nf.Size || of.Type != nf.Type)
                    return true; // moved or retyped
                matched = true;
                break;
            }
        }
        if (!matched)
            return true; // added (or renamed)
    }
    return false;
}

} // namespace ECS
} // namespace GameEngine
