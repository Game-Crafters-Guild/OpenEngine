#include "Terrain/Planet/PlanetLayerReferences.h"

#include "Terrain/TerrainZonePayloadSaver.h"

#include "Assets/AssetPathKey.h"
#include "Assets/AssetRegistry.h"
#include "Components/Terrain/Terrain.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Scene/SceneIO.h"

#include <algorithm>
#include <span>
#include <string>

namespace GameEngine::Editor
{

namespace
{

// `fileKey` is the AssetPathKey of a file. Two GUIDs can name one file (AssetRegistry::AddRedirect), so the files are
// compared.
bool NamesFile(const GUID& layer, const std::string& fileKey, const AssetRegistry& registry)
{
    AssetMetadata meta{};
    return registry.TryGetAssetMetadata(layer, meta) && AssetPathKey(meta.Path) == fileKey;
}

} // namespace

void PlanetLayerReferences::Observe(ECS::World& world)
{
    const size_t known = m_References.size();
    world.Query<ECS::Read<Components::Terrain>>().IncludeDisabled().Each(
        [this](ECS::EntityHandle planet, const Components::Terrain& terrain)
        {
            const GUID layer = terrain.HeightLayerGuid.ToGuid();
            if (!layer.IsNull() && !Has(planet, layer, layer))
                m_References.push_back({planet, layer, layer});
        });
    for (Reference& reference : std::span(m_References).subspan(known))
        reference.InSubscene = Scene::IsEntityOfSubscene(world, reference.Planet);
}

void PlanetLayerReferences::ObserveSaved(ECS::World& world)
{
    std::erase_if(m_References, [](const Reference& reference) { return reference.Planet == ECS::EntityHandle{}; });
    m_SavedLayersKnown = true;
    Observe(world);
    for (Reference& reference : m_References)
    {
        const auto* terrain = world.GetComponent<Components::Terrain>(reference.Planet);
        reference.Saved = terrain && terrain->HeightLayerGuid.ToGuid() == reference.Layer;
    }
}

void PlanetLayerReferences::AddSavedOfUnknownPlanets(const std::optional<std::vector<GUID>>& layers)
{
    m_SavedLayersKnown = m_SavedLayersKnown && layers.has_value();
    if (!layers)
        return;
    for (const GUID& layer : *layers)
        m_References.push_back({.Layer = layer, .Current = layer, .Saved = true});
}

std::optional<std::vector<GUID>> PlanetLayerReferences::SavedLayersOutside(const ECS::World& world) const
{
    if (!m_SavedLayersKnown)
        return std::nullopt;
    std::vector<GUID> layers;
    for (const Reference& reference : m_References)
    {
        const auto* terrain = world.GetComponent<Components::Terrain>(reference.Planet);
        const bool inWorld = terrain && terrain->HeightLayerGuid.ToGuid() == reference.Layer;
        if (reference.Saved && !inWorld && std::ranges::find(layers, reference.Layer) == layers.end())
            layers.push_back(reference.Layer);
    }
    return layers;
}

void PlanetLayerReferences::Record(std::span<const PlacedScenePayload> placed, uint64 newestState)
{
    for (const PlacedScenePayload& payload : placed)
    {
        // An emptied sculpt has no file: the undo of its last stroke brings the reference before the save back.
        if (payload.Kind != ECS::GetComponentTypeId<Components::Terrain>() || payload.After.IsNull())
            continue;
        // A chain of saves resolves in one step: every reference that was Before is After now.
        if (payload.Before != payload.After && !payload.Before.IsNull())
        {
            for (Reference& reference : m_References)
            {
                if (reference.Planet != payload.Entity || reference.Current != payload.Before)
                    continue;
                reference.Current = payload.After;
                reference.LastState = std::min(reference.LastState, newestState);
            }
            if (!Has(payload.Entity, payload.Before, payload.After))
                m_References.push_back({payload.Entity, payload.Before, payload.After, newestState});
        }
        if (!Has(payload.Entity, payload.After, payload.After))
            m_References.push_back({payload.Entity, payload.After, payload.After});
    }
}

GUID PlanetLayerReferences::Resolve(ECS::EntityHandle planet, const GUID& layer, uint64 state) const
{
    // Of the saves that replaced `layer`, the first one after `state` counts.
    const Reference* found = nullptr;
    for (const Reference& reference : m_References)
        if (reference.Planet == planet && reference.Layer == layer && state <= reference.LastState &&
            (!found || reference.LastState < found->LastState))
            found = &reference;
    return found ? found->Current : layer;
}

void PlanetLayerReferences::ForgetReplaced()
{
    std::erase_if(m_References, [](const Reference& reference) { return reference.LastState != kEachState; });
}

std::vector<PlanetLayerReferences::FormerLayer> PlanetLayerReferences::FormerLayers(const ECS::World& world) const
{
    std::vector<FormerLayer> layers;
    for (const Reference& reference : m_References)
    {
        const auto* terrain = world.GetComponent<Components::Terrain>(reference.Planet);
        const bool held = terrain && terrain->HeightLayerGuid.ToGuid() == reference.Current;
        // The references of one planet can be one layer now.
        const bool listed = std::ranges::any_of(
            layers, [&](const FormerLayer& layer)
            { return layer.Planet == reference.Planet && layer.Layer == reference.Current; });
        if (!held && !listed && reference.Planet != ECS::EntityHandle{})
            layers.push_back({reference.Planet, reference.Current, reference.InSubscene});
    }
    return layers;
}

bool PlanetLayerReferences::IsNamedByAnother(ECS::EntityHandle planet, const std::filesystem::path& layerFile,
                                             const AssetRegistry& registry) const
{
    if (!m_SavedLayersKnown)
        return true;
    const std::string fileKey = AssetPathKey(layerFile);
    return std::ranges::any_of(m_References, [&](const Reference& reference)
                               { return reference.Planet != planet && NamesFile(reference.Current, fileKey, registry); });
}

bool PlanetLayerReferences::IsSavedFileOfAnother(ECS::EntityHandle planet, bool inSubscene,
                                                 const std::filesystem::path& layerFile,
                                                 const AssetRegistry& registry) const
{
    if (!m_SavedLayersKnown)
        return true;
    const std::string fileKey = AssetPathKey(layerFile);
    return std::ranges::any_of(m_References,
                               [&](const Reference& reference) {
                                   return reference.Saved && reference.Planet != planet
                                       && !(inSubscene && reference.InSubscene)
                                       && NamesFile(reference.Layer, fileKey, registry);
                               });
}

bool PlanetLayerReferences::Has(ECS::EntityHandle planet, const GUID& layer, const GUID& current) const
{
    return std::ranges::any_of(m_References, [&](const Reference& reference)
                               { return reference.Planet == planet && reference.Layer == layer &&
                                        reference.Current == current; });
}

} // namespace GameEngine::Editor
