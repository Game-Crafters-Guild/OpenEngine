#pragma once

#include "ECS/Component/ComponentMigration.h"
#include "ECS/Reflection.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

// The keys of the lines that a scene has for the fields of a component. A field has one line, under its name. An array
// of assets has a line for each element, "Layer20". An array of structs has a line for each field of each element,
// "Layer20.Mesh". A field name can end in a digit, so a key alone does not show where the name ends: the known fields
// decide.

namespace GameEngine::ECS
{

/// The index that follows the field name `name` in `segment`, a scene key up to its first dot, in any letter case.
/// Nullopt when `segment` is not this name and an index as a save writes it: "07" is none.
[[nodiscard]] std::optional<std::uint32_t> SceneKeyIndexAfter(std::string_view segment, std::string_view name);

/// The number of elements of `field` that have a scene key: 0 when it is not an array of assets or of structs. The
/// struct comes from `structs`, or from the registry when `structs` does not have it.
[[nodiscard]] std::uint32_t CountElementsWithKeys(const FieldInfo& field, std::span<const StructTable> structs = {});

/// Whether a save writes lines for `field`. False for a hidden or runtime-only field, for a kind with no scene form (raw
/// bytes, a 4x4 matrix) and for an array of structs with no field table. `structs` as in CountElementsWithKeys. An array
/// of assets inside an element of an array of structs has no line either: the caller knows the place of the field.
[[nodiscard]] bool HasSceneLines(const FieldInfo& field, std::span<const StructTable> structs = {});

/// The field of `fields` that the scene key `key` belongs to; null when no name fits. When more than one name fits, a
/// field for which a save can write a line with this key goes first, then an array that has the element, and then the
/// longest name wins. `structs` as in CountElementsWithKeys.
[[nodiscard]] const FieldInfo* FieldOfSceneKey(std::string_view key, std::span<const FieldInfo> fields,
                                               std::span<const StructTable> structs = {});

/// The field of the registered type `typeId` with the name `key`, when the key belongs to that field (FieldOfSceneKey).
/// Null when the key is the one of an element: "Pool2" can be the line of Pool[2].
[[nodiscard]] const FieldInfo* FieldNamedByKey(ComponentTypeId typeId, std::string_view key);

} // namespace GameEngine::ECS
