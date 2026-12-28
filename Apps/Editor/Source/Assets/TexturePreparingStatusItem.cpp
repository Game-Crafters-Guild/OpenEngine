#include "Assets/TexturePreparingStatusItem.h"

#include "Assets/AssetManager.h"
#include "Assets/TextureCookActivity.h"
#include "Core/Engine.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/TextureService.h"

#include <algorithm>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
TexturePreparingCounts ReadEngineCounts()
{
    TexturePreparingCounts counts;
    EngineCore& engine = EngineCore::GetInstance();
    if (AssetManager* assets = engine.TryGetAssetManager())
        counts.Cooking = assets->GetTextureCookActivity().CookingCount();
    if (Engine::Renderer::RenderServices* renderServices = engine.GetRenderServices())
        counts.AwaitedByMaterials = renderServices->Textures().PendingMaterialTextureCount();
    return counts;
}

size_t PreparingCount(const TexturePreparingCounts& counts)
{
    return std::max(counts.Cooking, counts.AwaitedByMaterials);
}
} // namespace

StatusBarItemDisplay TexturePreparingStatusDisplay(const TexturePreparingCounts& counts)
{
    const size_t preparing = PreparingCount(counts);
    if (preparing == 0)
        return {};
    const std::string textures =
        preparing == 1 ? std::string("1 texture") : std::to_string(preparing) + " textures";
    return {"Preparing " + textures, textures + " still preparing; clears when done"};
}

StatusBarItem MakeTexturePreparingStatusItem(std::function<TexturePreparingCounts()> counts)
{
    // The kept display holds the text for `shown` textures (none at the first poll), so an
    // unchanged count leaves it as it is and asks for no memory.
    return StatusBarItem{"TexturesPreparing",
                         [counts = std::move(counts), shown = size_t{0}](StatusBarItemDisplay& display) mutable {
                             const TexturePreparingCounts now = counts();
                             if (PreparingCount(now) == shown)
                                 return;
                             shown = PreparingCount(now);
                             display = TexturePreparingStatusDisplay(now);
                         }};
}

void RegisterTexturePreparingStatusItem(StatusBarItemRegistry& registry)
{
    registry.Register(MakeTexturePreparingStatusItem(&ReadEngineCounts));
}

} // namespace GameEngine::Editor
