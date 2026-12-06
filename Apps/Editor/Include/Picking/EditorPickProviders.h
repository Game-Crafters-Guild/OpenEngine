#pragma once

// EditorPickProviders — scene-view picking for plugin-owned entities whose
// rendered mesh is runtime-generated (no MeshRenderer). A provider describes
// WHAT to pick as data (a synthetic mesh identity); every raycast mechanism
// (BVH cache, TLAS sectors, layer masks, ignore lists) stays inside the
// engine's Scene::RaycastScene, which Picking::PickScene hands these meshes
// to as Scene::RaycastMesh data — nothing from the MeshPicking module
// crosses the DLL boundary.
//
// Lives in EditorSDK.dll (one registry instance across Editor.exe and
// editor-kind package modules). Replace-by-typeId registration, matching the
// module hot-reload contract of the other editor registries.

#include "AssetCore/GUID.h"
#include "ECS/ECS.h"
#include "ECS/ModuleRegistration.h"
#include "Rendering/RenderLayerMask.h"
#include "Types/FlatMap.h"

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Editor
{
class EditorModuleRegistries;
}

namespace GameEngine::Editor::Picking
{

// A runtime mesh presented to the picking service as if it were a
// MeshRenderer: the GPU mesh to raycast and the model GUID for BVH caching.
struct SyntheticMeshPick
{
    std::uint64_t MeshGpuHandleId = 0; // raw MeshGPUHandle id (0 = mesh not built)
    GUID ModelAssetGuid{};
    Rendering::RenderLayerMask RenderLayers;
};

struct EditorPickProvider
{
    // Per-entity resolve: fills `outPick` when the entity is currently
    // pickable through this provider (component present, enabled, mesh
    // built). Used for restricted-entity tests.
    std::function<bool(ECS::World&, ECS::EntityHandle, SyntheticMeshPick&)> Resolve;
    // Scene-wide enumeration: invoke `emit` for every pickable entity. The
    // provider owns the typed ECS query; disabled entities must be skipped.
    std::function<void(ECS::World&,
                       const std::function<void(ECS::EntityHandle, const SyntheticMeshPick&)>& emit)>
        Enumerate;
};

class EditorPickProviderRegistry
{
public:
    static EditorPickProviderRegistry& Get();

    void Register(ECS::ComponentTypeId typeId, EditorPickProvider provider);

    // Stable snapshot for iteration during a pick.
    std::vector<EditorPickProvider> Snapshot() const;

    // C12 editor-kind unload refusal diagnostics: append a description of
    // every entry attributed to `moduleId` (provider callables are module code
    // and pin its images mapped).
    void AppendModulePins(std::string_view moduleId, std::vector<std::string>& outPins) const;

private:
    friend class ::GameEngine::Editor::EditorModuleRegistries;

    EditorPickProviderRegistry() = default;

    /// Drops every pick provider stamped with `{moduleId, generation}` before an aborted module
    /// image is unmapped.
    std::size_t PurgeModuleRegistrations(std::string_view moduleId, std::uint64_t generation);

    struct Entry
    {
        EditorPickProvider Provider;
        ECS::ModuleRegistrationStamp Module;
    };

    mutable std::mutex m_Mutex;
    FlatMap<ECS::ComponentTypeId, Entry> m_Providers;
};

} // namespace GameEngine::Editor::Picking
