#pragma once

#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Mathematics/Vector3.h"
#include "Types/Types.h"

#include <cstddef>
#include <optional>
#include <string_view>
#include <type_traits>
#include <variant>

namespace GameEngine::AIECS
{

/// The type of the value of an argument of a task or a condition.
enum class AiArgumentType : uint8
{
    Number,      ///< A finite float32, for example a distance or a score.
    WholeNumber, ///< A uint32, for example a count of AI ticks.
    Vector3,     ///< A Mathematics::Vector3, for example a point or a direction in world space.
    Asset,       ///< An asset of the project, by its GUID, for example a sound to play.
    Entity,      ///< A scene entity, through an entity parameter of the program that each agent fills in.
};

/// The value of an Entity argument: the id of an entity parameter in the program file's "parameters".
struct AiEntityArgument
{
    uint32 Parameter = 0;

    bool operator==(const AiEntityArgument&) const = default;
};

/// The value of one argument. The index of the alternative is its AiArgumentType.
using AiArgumentValue = std::variant<float32, uint32, Mathematics::Vector3, GUID, AiEntityArgument>;

static_assert(std::is_same_v<std::variant_alternative_t<static_cast<size_t>(AiArgumentType::Number), AiArgumentValue>,
                             float32>);
static_assert(
    std::is_same_v<std::variant_alternative_t<static_cast<size_t>(AiArgumentType::WholeNumber), AiArgumentValue>,
                   uint32>);
static_assert(std::is_same_v<std::variant_alternative_t<static_cast<size_t>(AiArgumentType::Vector3), AiArgumentValue>,
                             Mathematics::Vector3>);
static_assert(
    std::is_same_v<std::variant_alternative_t<static_cast<size_t>(AiArgumentType::Asset), AiArgumentValue>, GUID>);
static_assert(std::is_same_v<std::variant_alternative_t<static_cast<size_t>(AiArgumentType::Entity), AiArgumentValue>,
                             AiEntityArgument>);

/// One argument of a task or a condition, as its registration gives it (AiTaskDefinition::Arguments,
/// AiRegistry::RegisterCondition). The registry keeps its own copy of the text.
struct AiArgument
{
    /// The key that a program file writes in the item's "arguments". Not empty, and one name per task or condition.
    std::string_view Name;
    AiArgumentType Type = AiArgumentType::Number;
    /// The value when the file gives none, of the type `Type`. Empty: each file that uses the task or the condition
    /// gives the argument. An Entity argument has no default.
    std::optional<AiArgumentValue> Default;
    /// The words the editor shows for the argument, for example "Wait time". Empty: the editor shows Name.
    std::string_view Caption;
    /// The unit of the value, for example "ticks" or "m". Empty: the value has no unit.
    std::string_view Unit;
    /// For an Asset argument: the type of asset it takes. Unknown takes an asset of any type.
    AssetType AssetKind = AssetType::Unknown;
};

} // namespace GameEngine::AIECS
