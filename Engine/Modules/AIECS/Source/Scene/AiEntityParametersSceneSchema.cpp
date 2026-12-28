#include "AIECS/Components/AiEntityParameters.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/ECSTemplates.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneIOContext.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Scene/SceneValue.h"
#include "Types/StringUtils.h"

#include <cstddef>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::AIECS
{
namespace
{

// The rule of the entities line, as a refusal states it.
std::string DescribeEntities()
{
    return "expected a list of at most " + std::to_string(Components::AiEntityParameters::kCapacity) +
           " pairs (parameter id, \"entity id\"), such as [(1, \"camp_2.gate\")], with an id of its own in each pair";
}

// Reads the pairs of the entities line. An entity id that the load does not hold reads as an invalid handle, as a
// scene's other entity references do; the check of the entity parameters then refuses the agent with the fix.
bool ReadEntities(const Scene::SceneReadContext& ctx, std::string_view text, Components::AiEntityParameters& out,
                  std::string* outError)
{
    Scene::SceneValue list;
    if (!Scene::ParseValue(text, list, outError))
        return false;
    Components::AiEntityParameters parameters{};
    bool read = list.Kind == Scene::SceneValueKind::Array;
    for (size_t index = 0; read && index < list.Items.size(); ++index)
    {
        const Scene::SceneValue& pair = list.Items[index];
        long long id = 0;
        ECS::EntityHandle entity;
        read = pair.Kind == Scene::SceneValueKind::Tuple && pair.Items.size() == 2 &&
               Scene::TryReadIntValue(pair.Items[0], id) && id >= 0 && id <= std::numeric_limits<uint32>::max() &&
               pair.Items[1].Kind == Scene::SceneValueKind::String &&
               Scene::TryResolveEntityReference(ctx, Scene::FormatQuoted(pair.Items[1].StringValue), entity);
        for (uint8 earlier = 0; read && earlier < parameters.Count; ++earlier)
            read = parameters.Ids[earlier] != static_cast<uint32>(id);
        read = read && parameters.Set(static_cast<uint32>(id), entity);
    }
    if (!read)
    {
        if (outError)
            *outError = DescribeEntities();
        return false;
    }
    // Field by field, so that the stored padding bytes of `out` stay as they are.
    out.Ids = parameters.Ids;
    out.Entities = parameters.Entities;
    out.Count = parameters.Count;
    return true;
}

// The scene schema of AiEntityParameters: each pair saves as the parameter's id and a reference to the entity, as
// AiAgent.group does. The rows Ids, Entities and Count are all of the component.
class AiEntityParametersSceneSchema final : public Scene::ISceneComponentSchema
{
  public:
    std::string_view GetComponentName() const override { return "AiEntityParameters"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override
    {
        return ECS::GetComponentTypeId<Components::AiEntityParameters>();
    }

    // A value line can name an entity.
    bool LinesFollowComponentBytes() const override { return false; }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity, const Scene::SceneWriteContext& ctx,
                   std::vector<std::string>& outLines) const override
    {
        const auto* parameters = world.GetComponent<Components::AiEntityParameters>(entity);
        if (parameters == nullptr)
            return;
        std::vector<std::string> pairs;
        for (uint8 index = 0; index < parameters->GetPairCount(); ++index)
        {
            std::string reference = Scene::FormatEntityReferenceForSave(ctx, parameters->Entities[index]);
            pairs.push_back("(" + std::to_string(parameters->Ids[index]) + ", " +
                            (reference.empty() ? Scene::FormatQuoted({}) : reference) + ")");
        }
        outLines.push_back("AiEntityParameters.entities = [" + Join(pairs, ", ") + "]");
    }

    bool ApplyProperty(ECS::World& world, ECS::EntityHandle entity, const Scene::SceneReadContext& ctx,
                       std::string_view property, std::string_view value, std::string* outError) const override
    {
        if (property != "entities")
            return Scene::ReportUnknownField(ctx, GetComponentName(), property, outError);
        Components::AiEntityParameters parameters{};
        Scene::CopyStoredComponent(parameters, world.GetComponent<Components::AiEntityParameters>(entity));
        if (!ReadEntities(ctx, value, parameters, outError))
            return false;
        if (Components::AiEntityParameters* existing = world.GetComponentForWrite<Components::AiEntityParameters>(entity))
            *existing = parameters;
        else
            world.AddComponentImmediate(entity, parameters);
        return true;
    }

    bool AddDefault(ECS::World& world, ECS::EntityHandle entity, std::string*) const override
    {
        if (world.GetComponent<Components::AiEntityParameters>(entity) == nullptr)
            world.AddComponentImmediate(entity, Components::AiEntityParameters{});
        return true;
    }

    bool Remove(ECS::World& world, ECS::EntityHandle entity) const override
    {
        world.RemoveComponentImmediate<Components::AiEntityParameters>(entity);
        return true;
    }
};

// A prefab copy is a clone of the prefab's template, and a clone points an entity field at the copy's own entity
// only when the field is in the type's field table. The table holds every field, hidden from the Inspector.
constexpr ECS::FieldInfo kCloneFields[] = {
    {"Ids", offsetof(Components::AiEntityParameters, Ids), sizeof(Components::AiEntityParameters::Ids),
     ECS::FieldTypeId::UInt32, 0, ECS::FieldFlags::Hidden},
    {"Entities", offsetof(Components::AiEntityParameters, Entities), sizeof(Components::AiEntityParameters::Entities),
     ECS::FieldTypeId::EntityHandle, 0, ECS::FieldFlags::Hidden},
    {"Count", offsetof(Components::AiEntityParameters, Count), sizeof(Components::AiEntityParameters::Count),
     ECS::FieldTypeId::UInt8, 0, ECS::FieldFlags::Hidden},
};

bool RegisterCloneFields()
{
    ECS::ComponentFieldRegistry::Register(ECS::GetComponentTypeId<Components::AiEntityParameters>(), kCloneFields);
    return true;
}

[[maybe_unused]] const bool kCloneFieldsRegistered = RegisterCloneFields();

} // namespace

GE_REGISTER_SCENE_SCHEMA(AiEntityParametersSceneSchema)

} // namespace GameEngine::AIECS
