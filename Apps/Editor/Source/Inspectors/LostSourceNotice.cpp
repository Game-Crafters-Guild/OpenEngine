#include "Inspectors/LostSourceNotice.h"

#include "InspectorRegistry.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Scene/SceneIO.h"

#include <string>

namespace GameEngine::Editor
{

void AddLostSourceNotice(const InspectorContext& context)
{
    if (!context.World)
        return;
    for (const std::string& text : {Scene::DescribeLostParent(*context.World, context.Entity),
                                    Scene::DescribeLostPrefab(*context.World, context.Entity)})
        if (!text.empty())
            InspectorUI::AddNotice(context.Parent, text, EditorUI::InspectorNotice::Kind::Warning);
}

} // namespace GameEngine::Editor
