#include "DebugServer/Components/SchemaComponentApply.h"

#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECS.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Scene/SceneIOContext.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Scene/SceneValue.h"
#include "Types/FormatNumber.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <vector>

namespace GameEngine::Editor
{

using json = nlohmann::json;

namespace
{

// Every component an entity carries, as bytes, so a refused request can put the entity back as it
// found it. A schema key may write a component other than the one it is named for (Terrain's grass
// keys write TerrainGrass, its planet relief keys TerrainPlanetRelief, grassEnabled the grass
// component's enable tag), so the whole entity is the unit of the request.
struct EntityComponentSnapshot
{
    std::vector<ECS::ComponentTypeId> Types;
    std::vector<std::vector<uint8_t>> Bytes; // parallel to Types; empty for a tag
};

std::vector<ECS::ComponentTypeId> ComponentTypesOf(const ECS::World& world, ECS::EntityHandle entity)
{
    const ECS::Archetype* archetype = world.GetEntityArchetype(entity);
    return archetype ? archetype->GetSignature().GetComponents() : std::vector<ECS::ComponentTypeId>{};
}

EntityComponentSnapshot CaptureEntity(const ECS::World& world, ECS::EntityHandle entity)
{
    EntityComponentSnapshot snapshot;
    snapshot.Types = ComponentTypesOf(world, entity);
    snapshot.Bytes.resize(snapshot.Types.size());
    for (std::size_t i = 0; i < snapshot.Types.size(); ++i)
        world.CaptureComponentBytes(entity, snapshot.Types[i], snapshot.Bytes[i]);
    return snapshot;
}

// Removes what the request added, then writes every captured component back.
void RestoreEntity(ECS::World& world, ECS::EntityHandle entity, const EntityComponentSnapshot& snapshot)
{
    for (const ECS::ComponentTypeId type : ComponentTypesOf(world, entity))
    {
        if (std::find(snapshot.Types.begin(), snapshot.Types.end(), type) == snapshot.Types.end())
            world.RemoveComponentByTypeIdImmediate(entity, type);
    }
    for (std::size_t i = 0; i < snapshot.Types.size(); ++i)
        world.SetComponentBytesImmediate(entity, snapshot.Types[i], snapshot.Bytes[i].data(),
                                         snapshot.Bytes[i].size());
}

std::vector<std::string> SavedLines(const ECS::World& world, ECS::EntityHandle entity,
                                    const Scene::ISceneComponentSchema& schema)
{
    std::vector<std::string> lines;
    schema.Serialize(world, entity, Scene::SceneWriteContext::WithoutWorld(), lines);
    return lines;
}

// JSON has no NaN or infinity, so only finite numbers become JSON numbers; non-finite values stay
// as their saved text so a read written back keeps them.
bool IsFiniteSceneNumber(const Scene::SceneValue& value)
{
    return value.Kind == Scene::SceneValueKind::Int ||
           (value.Kind == Scene::SceneValueKind::Float && std::isfinite(value.FloatValue));
}

json SceneNumberToJson(const Scene::SceneValue& value)
{
    return value.Kind == Scene::SceneValueKind::Int ? json(value.IntValue) : json(value.FloatValue);
}

// Numbers, bools and (x, y, z) become JSON values; any other text stays as it is saved, which the
// writer passes back to the schema unchanged.
json SavedValueToJson(std::string_view text)
{
    Scene::SceneValue value;
    if (!Scene::ParseValue(text, value))
        return std::string(text);
    if (value.Kind == Scene::SceneValueKind::Bool)
        return value.BoolValue;
    if (IsFiniteSceneNumber(value))
        return SceneNumberToJson(value);
    if (value.Kind == Scene::SceneValueKind::Tuple && value.Items.size() == 3 &&
        std::all_of(value.Items.begin(), value.Items.end(), IsFiniteSceneNumber))
        return json::array({SceneNumberToJson(value.Items[0]), SceneNumberToJson(value.Items[1]),
                            SceneNumberToJson(value.Items[2])});
    return std::string(text);
}

// An integer keeps its integer text: a parser that takes only an integer reads it, and a 64-bit value
// stays exact. Any other number is the shortest text that reads back as the same double.
std::string JsonNumberToSceneText(const json& number)
{
    if (number.is_number_unsigned())
        return std::to_string(number.get<uint64_t>());
    if (number.is_number_integer())
        return std::to_string(number.get<int64_t>());
    return FormatDouble(number.get<double>());
}

bool AreJsonNumbers(const json& x, const json& y, const json& z)
{
    return x.is_number() && y.is_number() && z.is_number();
}

std::string JsonNumbersToSceneTuple(const json& x, const json& y, const json& z)
{
    return "(" + JsonNumberToSceneText(x) + ", " + JsonNumberToSceneText(y) + ", " + JsonNumberToSceneText(z) + ")";
}

// The inverse of SavedValueToJson: the text the schema's parsers read (ParseF32, ParseU32, ParseBool,
// ParseFloat3). An enum is its int index. No text for a JSON value of another shape.
std::optional<std::string> JsonToSceneText(const json& value)
{
    if (value.is_boolean())
        return value.get<bool>() ? "true" : "false";
    if (value.is_number())
        return JsonNumberToSceneText(value);
    // The empty string is the quoted empty token: a read emits it for an unset reference, and every
    // reference property reads it as "clear". Bare empty text is no value to the schema's parser.
    if (value.is_string())
        return value.get<std::string>().empty() ? "\"\"" : value.get<std::string>();
    if (value.is_array() && value.size() == 3 && AreJsonNumbers(value[0], value[1], value[2]))
        return JsonNumbersToSceneTuple(value[0], value[1], value[2]);
    if (value.is_object() && value.contains("x") && value.contains("y") && value.contains("z") &&
        AreJsonNumbers(value["x"], value["y"], value["z"]))
        return JsonNumbersToSceneTuple(value["x"], value["y"], value["z"]);
    return std::nullopt;
}

void ReplaySavedLines(ECS::World& world, ECS::EntityHandle entity, const Scene::ISceneComponentSchema& schema,
                      const std::vector<std::string>& lines)
{
    std::string_view key;
    std::string_view value;
    for (const std::string& line : lines)
    {
        if (Scene::SplitComponentLine(line, schema.GetComponentName(), key, value))
            schema.ApplyProperty(world, entity, Scene::SceneReadContext{}, ToLowerAscii(key), value, nullptr);
    }
}

} // namespace

std::string ApplyComponentViaSchema(ECS::World& world, ECS::EntityHandle entity,
                                    const std::string& componentName,
                                    const Scene::ISceneComponentSchema& schema, const json& values)
{
    // A request is all or nothing for the entity: a refusal restores every component as it was.
    const EntityComponentSnapshot before = CaptureEntity(world, entity);

    Scene::SceneReadContext loadCtx{};
    std::string err;
    bool anyApplied = false;
    for (auto it = values.begin(); it != values.end(); ++it)
    {
        const std::string key = ToLowerAscii(it.key());
        const std::optional<std::string> valStr = JsonToSceneText(it.value());
        if (!valStr)
        {
            RestoreEntity(world, entity, before);
            return "Unsupported value type for " + componentName + "." + it.key();
        }
        if (!schema.ApplyProperty(world, entity, loadCtx, key, *valStr, &err))
        {
            RestoreEntity(world, entity, before);
            return componentName + "." + it.key() + ": " + (err.empty() ? "invalid value" : err);
        }
        anyApplied = true;
    }
    if (!anyApplied && !schema.AddDefault(world, entity, &err))
        return "Could not add " + componentName + ": " + (err.empty() ? "AddDefault failed" : err);
    return {};
}

json ReadComponentViaSchema(const ECS::World& world, ECS::EntityHandle entity, const Scene::ISceneComponentSchema& schema)
{
    json out = json::object();
    std::string_view key;
    std::string_view value;
    for (const std::string& line : SavedLines(world, entity, schema))
    {
        if (Scene::SplitComponentLine(line, schema.GetComponentName(), key, value))
            out[std::string(key)] = SavedValueToJson(value);
    }
    return out;
}

bool IsSplineComponentName(std::string_view componentName)
{
    return EqualsIgnoreCase(componentName, "SplineComponent") || EqualsIgnoreCase(componentName, "Spline");
}

ECS::ComponentTypeId ResolveComponentTypeIdByName(const std::string& componentName)
{
    if (const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find(componentName))
        return schema->GetOwnedComponentType();
    if (!Scene::SceneSchemaRegistry::DescribeUnclearName(componentName).empty())
        return 0;
    if (const ECS::ComponentTypeId reflected = ECS::ComponentFieldRegistry::FindByName(componentName);
        reflected != 0)
        return reflected;
    const std::string suffix = "::" + componentName;
    for (const auto& regName : ECS::ComponentRegistry::GetAllComponentNames())
    {
        const bool match = (regName == componentName) ||
                           (regName.size() >= suffix.size() &&
                            regName.compare(regName.size() - suffix.size(), suffix.size(), suffix) == 0);
        if (match)
            return ECS::ComponentRegistry::GetComponentTypeId(regName);
    }
    return 0;
}

std::string DebugPortComponentName(ECS::ComponentTypeId typeId, std::string_view registeredName)
{
    const std::size_t scope = registeredName.rfind("::");
    std::string shortName(scope == std::string_view::npos ? registeredName : registeredName.substr(scope + 2));
    const ECS::ComponentTypeId meant = ResolveComponentTypeIdByName(shortName);
    const bool isUnclear = meant == 0 && !Scene::SceneSchemaRegistry::DescribeUnclearName(shortName).empty();
    if (meant == typeId || (meant == 0 && !isUnclear))
        return shortName;
    std::string fullName = Scene::SceneSchemaRegistry::FullComponentName(typeId);
    return fullName.empty() ? std::string(registeredName) : fullName;
}

std::string ApplySplineComponentValues(ECS::World& world, ECS::EntityHandle entity, const json& values)
{
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find("Spline");
    if (!schema)
        return "The Spline scene schema is not registered";
    // The knots live in the spline service, outside the bytes a refusal restores, so the spline's
    // own saved lines are applied again to put them back.
    const std::vector<std::string> before = SavedLines(world, entity, *schema);
    std::string refusal = ApplyComponentViaSchema(world, entity, "SplineComponent", *schema, values);
    if (!refusal.empty())
        ReplaySavedLines(world, entity, *schema, before);
    return refusal;
}

} // namespace GameEngine::Editor
