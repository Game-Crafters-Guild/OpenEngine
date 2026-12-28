#include "SplineRecipes/Recipe/RecipeMaterials.h"

#include "Assets/AssetManager.h"
#include "Core/Engine.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Engine/Rendering/RenderServices.h"
#include "Logger/Logger.h"

#include <chrono>
#include <future>
#include <mutex>
#include <utility>
#include <vector>

namespace GameEngine::SplineRecipes
{

struct RecipeMaterials::ImportedFiles
{
    std::mutex Mutex;
    std::vector<GUID> Materials;
};

RecipeMaterials::RecipeMaterials() = default;
RecipeMaterials::~RecipeMaterials() = default;

bool RecipeMaterials::Update(Engine::Renderer::RenderServices* renderServices)
{
    if (!renderServices)
        return false;
    bool changed = ReadImports();
    const Engine::Renderer::MaterialRegistry& registry = renderServices->Materials().Registry();
    // At rest nothing left the registry, so no registered material is looked up.
    const uint64 unregisteredBefore = std::exchange(m_UnregisterRevision, registry.GetUnregisterRevision());
    const bool someLeft = unregisteredBefore != m_UnregisterRevision;
    for (auto& [material, named] : m_Materials)
    {
        if (named.Current == State::Registered)
        {
            if (!someLeft || registry.Find(material))
                continue;
            // A material that left memory is no longer registered: it loads again.
            RequestLoad(named, material);
        }
        const State state = Advance(*renderServices, named, material);
        if (std::exchange(named.Current, state) == state)
            continue;
        ++named.Revision;
        changed = true;
    }
    return changed;
}

Components::MaterialRef RecipeMaterials::Bindable(Engine::Renderer::RenderServices* renderServices,
                                                  const Components::MaterialRef& authored, const GUID& fallback)
{
    if (!renderServices || authored.IsNull() ||
        Follow(*renderServices, authored.ToGuid()).Current != State::Missing)
        return authored;
    return Components::MaterialRef(fallback);
}

uint64 RecipeMaterials::Revision(Engine::Renderer::RenderServices* renderServices,
                                 const Components::MaterialRef& material)
{
    if (!renderServices || material.IsNull())
        return 0;
    return Follow(*renderServices, material.ToGuid()).Revision;
}

void RecipeMaterials::Clear()
{
    m_ImportEvents.Reset();
    m_Imported.reset();
    m_Materials.Clear();
}

RecipeMaterials::NamedMaterial& RecipeMaterials::Follow(Engine::Renderer::RenderServices& renderServices,
                                                        const GUID& material)
{
    if (NamedMaterial* known = m_Materials.Find(material))
        return *known;
    ListenForImports();
    NamedMaterial& named = m_Materials.GetOrInsert(material);
    if (renderServices.Materials().Registry().Find(material))
        named.Current = State::Registered;
    else
        RequestLoad(named, material);
    return named;
}

void RecipeMaterials::RequestLoad(NamedMaterial& named, const GUID& material)
{
    AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    if (!assets)
        return;
    named.Load = std::make_unique<AssetFuture>(assets->LoadAssetAsync(material, AssetLoadPriority::Awaited));
    named.Current = State::Loading;
}

void RecipeMaterials::ListenForImports()
{
    AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    if (!assets || m_Imported)
        return;
    m_Imported = std::make_shared<ImportedFiles>();
    m_ImportEvents = AssetReloadInvalidator(
        assets->GetEventDispatcher(), AssetType::Material,
        [imported = m_Imported](const GUID& material)
        {
            std::lock_guard<std::mutex> lock(imported->Mutex);
            imported->Materials.push_back(material);
        },
        AssetReloadInvalidator::EventSet::ContentEvents);
}

RecipeMaterials::State RecipeMaterials::Advance(Engine::Renderer::RenderServices& renderServices, NamedMaterial& named,
                                                const GUID& material)
{
    const Engine::Renderer::MaterialRegistry& registry = renderServices.Materials().Registry();
    if (registry.Find(material))
    {
        named.Load.reset();
        return State::Registered;
    }
    if (!named.Load)
        return State::Missing;
    if (named.Load->wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        return State::Loading;

    const SharedPtr<Asset> asset = named.Load->get();
    named.Load.reset();
    Engine::Renderer::RegisterLoadedStandaloneMaterial(renderServices, material, asset.get());
    if (registry.Find(material))
        return State::Registered;
    Logger::Log::Warning("Spline recipe material {} could not be registered: its pieces draw with their fallback "
                         "material. Set a material asset that loads",
                         material.ToString());
    return State::Missing;
}

bool RecipeMaterials::ReadImports()
{
    if (!m_Imported)
        return false;
    std::vector<GUID> imported;
    {
        std::lock_guard<std::mutex> lock(m_Imported->Mutex);
        imported.swap(m_Imported->Materials);
    }
    bool changed = false;
    for (const GUID& material : imported)
    {
        NamedMaterial* named = m_Materials.Find(material);
        if (!named)
            continue;
        // The material system refreshes a registered material. One that is not may load now.
        if (named->Current != State::Registered)
            RequestLoad(*named, material);
        ++named->Revision;
        changed = true;
    }
    return changed;
}

} // namespace GameEngine::SplineRecipes
