#pragma once

#include "AssetCore/GUID.h"
#include "ECS/ECS.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/RenderLayerMask.h"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>

namespace GameEngine::Components
{
struct Transform;
}

namespace GameEngine::ECS
{
struct FieldInfo;
class World;
}

namespace GameEngine::Editor
{

class ComponentValueReader;

// A render layer field's value in a debug-server write (set_component): a list of layer numbers, as a JSON
// array ([1, 2]) or as the scene text ("[1, 2]"), or the words "all" and "none". The list is in ascending
// order, each layer once, 0 to 31. A refused value leaves `out` alone and puts the accepted forms, named by
// `key`, in `outError`.
bool ReadRenderLayerMaskValue(const nlohmann::json& value, std::string_view key, Rendering::RenderLayerMask& out,
                              std::string& outError);

// A reflected enum field's value in set_component: an enumerator name in any case, or a declared
// enumerator value as a JSON integer or a numeric string. A refusal leaves `out` alone and puts the
// field, the declared names and values and the value given in `outError`.
bool ReadEnumFieldValue(const nlohmann::json& value, const ECS::FieldInfo& field, std::int64_t& out,
                        std::string& outError);

// An entity field's value in set_component: the text of a live entity in `world` (ReadEntityJson), or JSON
// null, which clears the field and is what get_entity_components shows for an unset field. A refusal leaves
// `out` alone and puts the field, `key`, the accepted forms and the fix in `outError`.
bool ReadEntityFieldValue(const nlohmann::json& value, std::string_view key, const ECS::World& world,
                          ECS::EntityHandle& out, std::string& outError);

// A world position in a debug-port request (set_component, markup_create, markup_update): a JSON array of three
// finite numbers [x, y, z] in meters, the form get_entity_components shows. Each number is read as a double, so a value 300 km out keeps every bit. A refusal
// leaves `out` alone and puts `key`, the accepted form and the value given in `outError`.
bool ReadWorldPositionValue(const nlohmann::json& value, std::string_view key, Mathematics::WorldPosition& out,
                            std::string& outError);
// The GUID of the asset that an asset reference's text names (an asset path); GUID::Null() when none.
using AssetPathResolver = std::function<GUID(std::string_view path)>;

// Writes a set_component value to `field` in `component`, in the form get_entity_components shows. A struct array
// takes 0 to its capacity of objects, keeping unnamed, hidden and read-only sub-fields and resetting trailing slots'
// writable sub-fields to defaults. A refusal leaves `component` unchanged and names the field, kind, count and value.
bool WriteFieldValue(const nlohmann::json& value, const ECS::FieldInfo& field, const ECS::World& world,
                     const AssetPathResolver& resolveAssetPath, std::span<std::byte> component, std::string& outError);

// A Transform part in set_component: an object of the numbers x, y, z (rotation also w). A number it does not
// give keeps its value in `inOut`. Another form, key or entry is refused: `inOut` is unchanged and
// `outError` names `key` and the form.
bool MergePositionValue(const nlohmann::json& value, std::string_view key, Mathematics::WorldPosition& inOut,
                        std::string& outError);
bool MergeRotationValue(const nlohmann::json& value, std::string_view key, Mathematics::Quaternion& inOut,
                        std::string& outError);
bool MergeScaleValue(const nlohmann::json& value, std::string_view key, Mathematics::Vector3& inOut,
                     std::string& outError);

// A set_component write onto the stored Transform `inOut`: only the parts that `fields` names (position, rotation,
// scale) change. A scale keeps the direction of each basis column (BasisWithScale); a rotation composes the basis
// from it and the scale. A refusal leaves `inOut` unchanged and puts the part and the form in `outError`.
bool MergeTransformValue(ComponentValueReader& fields, Components::Transform& inOut, std::string& outError);

} // namespace GameEngine::Editor
