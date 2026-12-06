#include "Engine/Rendering/KeptViewNames.h"

namespace GameEngine::Engine::Renderer
{

const std::string& KeptViewNames::GetOrBuild(Rendering::ViewId view, NameKey key,
                                             FunctionRef<void(std::string&)> build)
{
    std::unique_ptr<std::string>& entry = m_Names.GetOrInsert(Key{view, key});
    if (entry)
        return *entry;
    entry = std::make_unique<std::string>();
    // `build` can add names to this table, which moves `entry`; the string stays at its address.
    std::string& name = *entry;
    build(name);
    return name;
}

void KeptViewNames::EraseView(Rendering::ViewId view)
{
    m_Names.EraseIf([view](const Key& key, const std::unique_ptr<std::string>&) { return key.View == view; });
}

void KeptViewNames::Clear()
{
    m_Names.Clear();
}

} // namespace GameEngine::Engine::Renderer
