#include "Inspectors/EditWindows/EntityEditWindows.h"

#include "ECS/World.h"
#include "InspectorRegistry.h"

#include <algorithm>
#include <cstdint>
#include <utility>

namespace GameEngine::Editor
{

bool EntityEditWindows::Target::IsThere() const
{
    const ECS::World* world = World.Resolve();
    return world && world->IsValid(Entity);
}

std::function<EditWindowScope*()> EntityEditWindows::ScopeFor(ECS::World* world, ECS::EntityHandle entity)
{
    return [this, target = Target{HistoryWorldRef(world), entity}] { return ScopeOf(target); };
}

void EntityEditWindows::Serve(InspectorContext& context)
{
    context.EditWindows = ScopeFor(context.World, context.Entity);
    context.GetWorld = [world = HistoryWorldRef(context.World)] { return world.Resolve(); };
    if (!context.OpenColorPickerWindow)
        return;
    context.OpenColorPickerWindow = [open = std::move(context.OpenColorPickerWindow), scopeOf = context.EditWindows](
                                        std::uint32_t argb, float intensity, ColorPickerCallbacks callbacks)
    {
        callbacks.scope = callbacks.editsAsset ? nullptr : scopeOf();
        if (callbacks.scope || callbacks.editsAsset)
            open(argb, intensity, std::move(callbacks));
    };
}

void EntityEditWindows::Update(bool isInPlay)
{
    const bool closesAll = std::exchange(m_IsInPlay, isInPlay) != isInPlay;
    // The end of a scope closes its windows.
    std::erase_if(m_Windows, [closesAll](const Windows& windows) { return closesAll || !windows.Of.IsThere(); });
}

EditWindowScope* EntityEditWindows::ScopeOf(const Target& target)
{
    if (!target.IsThere())
        return nullptr;
    const auto found = std::ranges::find_if(m_Windows, [&target](const Windows& windows)
                                            { return windows.Of.Entity == target.Entity &&
                                                     windows.Of.World.Resolve() == target.World.Resolve(); });
    if (found != m_Windows.end())
        return found->Scope.get();
    m_Windows.push_back({target, std::make_unique<EditWindowScope>([target] { return target.IsThere(); })});
    return m_Windows.back().Scope.get();
}

} // namespace GameEngine::Editor
