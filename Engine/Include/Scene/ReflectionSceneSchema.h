#pragma once

// ReflectionSceneSchema — a generic ISceneComponentSchema that serializes ANY reflected component
// via ComponentFieldRegistry + the FieldSerializerRegistry, reusing the same byte get/set the
// editor inspector uses (World::CaptureComponentBytes / ApplyComponentBytesImmediate) and the same
// default-construct-add the Add-Component menu uses (ComponentFactory::Create).
//
// It is synthesized per ComponentTypeId by SceneSchemaRegistry::Find and
// ReflectionSchemaForUnhandledType when a component has no hand-written schema, so it slots into the
// existing scene-IO call sites unchanged. Engine
// and user components share this one code path; hand-written schemas remain only as overrides for
// components with genuine non-field logic.

#include "ECS/Component/ComponentFieldRegistry.h" // ComponentTypeId
#include "Scene/SceneSchemaRegistry.h"  // ISceneComponentSchema

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine::ECS
{
struct ComponentLayoutChange;
struct FieldInfo;
} // namespace GameEngine::ECS

namespace GameEngine::Scene
{

// One field line of a component without the name of the component: "Speed" or "Table1.Count", and its value.
struct FieldLine
{
    std::string Key;
    std::string Value;

    bool operator==(const FieldLine&) const = default;
};

// Whether a field of the component or struct `typeId`, or of an element of one of its struct arrays, is an entity: its
// line names the entity by the id that the save gives it.
bool HoldsEntityField(ECS::ComponentTypeId typeId);

// Whether ReflectionSceneSchema::EnumerateAssetReferences can visit a reference in the component or struct `typeId`.
bool HoldsAssetField(ECS::ComponentTypeId typeId);

// Whether a load can give the line `key` of the component `typeId` to a field that is not named `name`.
bool ReadsAsAnotherField(ECS::ComponentTypeId typeId, std::string_view key, std::string_view name);

// Appends the lines that a save before the reload writes for `field`, one of change.OldFields. `bytes` are those of a
// `component` that still has the old layout. Reads the tables in `change`: the registry has the new ones.
void WriteReplacedFieldLines(const ECS::ComponentLayoutChange& change, std::string_view component,
                             const ECS::FieldInfo& field, std::span<const std::uint8_t> bytes,
                             const SceneWriteContext& ctx, std::vector<FieldLine>& out);

class ReflectionSceneSchema final : public ISceneComponentSchema
{
  public:
    // `name` is the name of the component in files, "Jumpable" or "Combat::Health". SceneSchemaRegistry::Find must
    // lead it back to `typeId` at a load.
    ReflectionSceneSchema(ECS::ComponentTypeId typeId, std::string name);

    std::string_view GetComponentName() const override { return m_Name; }
    // The type that this schema serializes, so IsPresent reads that type. The engine makes this schema on demand and
    // does not register it; a test that registers it claims the type (SceneSchemaRegistry::Register).
    ECS::ComponentTypeId GetOwnedComponentType() const override { return m_TypeId; }
    // False for a type that holds an entity field: its line names the entity by the id that the save gives it.
    bool LinesFollowComponentBytes() const override;
    // By the asset type of the field.
    bool IsSavedInSettings(const ECS::World& world, ECS::EntityHandle entity, std::string_view property) const override;
    void Serialize(const ECS::World& world, ECS::EntityHandle entity, const SceneWriteContext& ctx,
                   std::vector<std::string>& outLines) const override;
    bool ApplyProperty(ECS::World& world, ECS::EntityHandle entity, const SceneReadContext& ctx,
                       std::string_view property, std::string_view value, std::string* outError) const override;
    bool ApplyProperties(ECS::World& world, ECS::EntityHandle entity, const SceneReadContext& ctx,
                         std::span<const std::pair<std::string_view, std::string_view>> props,
                         std::string* outError, std::size_t* outFailedIndex) const override;
    bool AddDefault(ECS::World& world, ECS::EntityHandle entity, std::string* outError) const override;
    bool Remove(ECS::World& world, ECS::EntityHandle entity) const override;
    // Every non-null asset reference field (AssetRef<T>, arrays of them and the ones inside struct arrays), named by
    // the key its scene line uses ("Texture", "Meshes2", "Parts3.Mesh"), so ApplyProperty clears it.
    void EnumerateAssetReferences(const ECS::World& world, ECS::EntityHandle entity,
                                  const AssetRefVisitor& visitor) const override;

  private:
    ECS::ComponentTypeId m_TypeId;
    std::string m_Name;
};

} // namespace GameEngine::Scene
