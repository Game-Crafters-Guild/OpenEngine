#include "Editor/Registries/BuiltInStatusBarItems.h"

#include "Assets/TexturePreparingStatusItem.h"
#include "Editor/Vcs/VcsRemoteOperationStatusItem.h"

namespace GameEngine::Editor
{

void RegisterBuiltInStatusBarItems(StatusBarItemRegistry& registry)
{
    RegisterTexturePreparingStatusItem(registry);
    RegisterVcsRemoteOperationStatusItem(registry);
}

} // namespace GameEngine::Editor
