#include "Inspectors/InspectorComponent/ComponentTitle.h"

#include "Components/Animation/Animator.h"
#include "Components/Animation/ValueCurve.h"
#include "Components/Audio/AudioEmitter.h"
#include "Components/Audio/AudioListener.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/PrefabInstance.h"
#include "Components/Rendering/Camera.h"
#include "Components/Rendering/LODGroup.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/PostProcessVolume.h"
#include "Components/Rendering/ReflectionProbe.h"
#include "Components/Rendering/SkinnedMeshRenderer.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "Components/Rendering/Skybox.h"
#include "Components/Rendering/WindVolume.h"
#include "Components/SceneEntityTag.h"
#include "Components/SceneSubsceneInstance.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainGrass.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Components/Terrain/TerrainPlanetRelief.h"
#include "Components/Transform.h"
#include "Components/Video/VideoTextureComponent.h"
#include "Editor/Entities/EditorComponentTraits.h"
#include "Editor/Entities/EditorInspectorPseudoComponents.h"
#include "Editor/Entities/EntityDisplayName.h"
#include "Engine/Rendering/PostProcessEffectRegistry.h"
#include "PhysicsECS/Components/BoxColliderShape.h"
#include "PhysicsECS/Components/CapsuleColliderShape.h"
#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/Components/PhysicsCollider.h"
#include "PhysicsECS/Components/PhysicsColliderOwner.h"
#include "PhysicsECS/Components/PhysicsWorldSettingsComponent.h"
#include "PhysicsECS/Components/PlaneColliderShape.h"
#include "PhysicsECS/Components/SphereColliderShape.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "Types/FlatMap.h"

#include <cstddef>
#include <string_view>

namespace GameEngine::Editor
{
using namespace ECS;
using namespace Components;

namespace
{
// Titles of built-in components. TryFindComponentTypeByTitle reads a title back to its type for the
// component clipboard and the saved component settings, so a title here is also that type's key.
const FlatMap<ECS::ComponentTypeId, std::string>& GetComponentDisplayNames()
{
    static FlatMap<ECS::ComponentTypeId, std::string> s_Names;
    static bool s_Init = false;
    if (!s_Init)
    {
        s_Init = true;
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<Transform>(), "Transform");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<Components::WorldTransform>(), "World Transform");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<Name>(), "Name");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<Parent>(), "Parent");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<MeshRenderer>(), "Mesh Renderer");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<SkinnedMeshRenderer>(), "Skinned Mesh Renderer");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<Camera>(), "Camera");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<Light>(), "Light");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<PhysicsBody>(), "Physics Body");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<CharacterController>(), "Character Controller");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<PhysicsCollider>(), "Physics Collider");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<PhysicsColliderOwner>(), "Physics Collider Owner");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<PhysicsWorldSettingsComponent>(), "Physics World Settings");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<BoxColliderShape>(), "Box Collider");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<SphereColliderShape>(), "Sphere Collider");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<PlaneColliderShape>(), "Plane Collider");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<CapsuleColliderShape>(), "Capsule Collider");

        s_Names.InsertOrAssign(ECS::GetComponentTypeId<LODGroup>(), "LOD Group");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<SkyEnvironment>(), "Sky Environment");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<Skybox>(), "Skybox");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<Components::ReflectionProbe>(), "Reflection Probe");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<PostProcessVolume>(), "Post Process Volume");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<Components::WindVolume>(), "Wind Volume");
        // Post-process effect names come from the PostProcessEffectRegistry
        // descriptors (ComponentTitle consults it before this map).
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<LocalBounds>(), "World Bounds");

        s_Names.InsertOrAssign(ECS::GetComponentTypeId<AudioEmitter>(), "Audio Emitter");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<AudioListener>(), "Audio Listener");

        s_Names.InsertOrAssign(ECS::GetComponentTypeId<Animator>(), "Animator");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<ValueCurve>(), "Value Curve");

        s_Names.InsertOrAssign(ECS::GetComponentTypeId<SceneEntityTag>(), "Scene Entity Tag");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<PrefabInstance>(), "Prefab Instance");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<SceneSubsceneInstance>(), "Scene Subscene Instance");

        s_Names.InsertOrAssign(ECS::GetComponentTypeId<Components::Terrain>(), "Terrain");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<Components::TerrainPlanetRelief>(), "Planet Relief");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<Components::TerrainGrass>(), "Terrain Grass");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<Components::TerrainModifierVolume>(), "Terrain Modifier Volume");
        // Terrain effect names come from the canonical effect list in TerrainECS
        // (ComponentTitle consults it before this map), as post-process effect
        // names come from the PostProcessEffectRegistry.
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<Components::SplineComponent>(), "Spline");
        s_Names.InsertOrAssign(ECS::GetComponentTypeId<Components::VideoTextureComponent>(), "Video Texture");

        s_Names.InsertOrAssign(ECS::GetComponentTypeId<MeshRendererMaterialInspectorSection>(), "Material");
    }
    return s_Names;
}
} // namespace

bool TryFindComponentTypeByTitle(const std::string& name, ECS::ComponentTypeId& out)
{
    const auto& displayNames = GetComponentDisplayNames();
    for (const auto& kv : displayNames)
    {
        if (kv.second == name)
        {
            out = kv.first;
            return true;
        }
    }
    // Plugin-registered display names (clipboard paste / preset resolution
    // must round-trip package components, e.g. "Tree Generator").
    const auto registered = EditorComponentTraitsRegistry::Get().Snapshot();
    for (const auto& [typeId, traits] : *registered)
    {
        if (traits.DisplayName == name)
        {
            out = typeId;
            return true;
        }
    }
    // Post-process effect display names live in the effect registry.
    ECS::ComponentTypeId effectId{};
    Rendering::PostProcessEffectRegistry::ForEach(
        [&](const Rendering::PostProcessEffectDescriptor& d)
        {
            if (effectId == 0 && d.DisplayName == name)
                effectId = d.Type;
        });
    if (effectId != 0)
    {
        out = effectId;
        return true;
    }
    return false;
}

std::string ComponentTitle(ECS::ComponentTypeId typeId)
{
    // 0. Plugin-registered traits (editor package modules) — checked live, not
    //    folded into the static map: modules register at project open, after
    //    the map's one-time build.
    if (EditorComponentTraits traits;
        EditorComponentTraitsRegistry::Get().TryGet(typeId, traits) && !traits.DisplayName.empty())
        return traits.DisplayName;
    // 0b. Post-process effects carry their display name in the effect registry.
    if (const auto* effect = Rendering::PostProcessEffectRegistry::Find(typeId);
        effect && !effect->DisplayName.empty())
        return std::string(effect->DisplayName);
    // 0c. Terrain effects carry theirs in the canonical effect list, so the
    //     section header and the Add Effect picker cannot drift apart.
    if (const auto* terrainEffect = TerrainECS::FindTerrainEffectType(typeId))
        return std::string(terrainEffect->Title);
    // 1. The built-in titles (LocalBounds reads "World Bounds"). An entry that equals the
    //    derived title stays: it is the type's clipboard and saved-settings key.
    if (const std::string* displayName = GetComponentDisplayNames().Find(typeId))
        return *displayName;
    // 2. Every other component reads as its type name, so it needs no map entry.
    if (std::string words = ComponentTypeAsWords(typeId); !words.empty())
        return words;
    return "Component " + std::to_string(static_cast<std::size_t>(typeId));
}

} // namespace GameEngine::Editor
