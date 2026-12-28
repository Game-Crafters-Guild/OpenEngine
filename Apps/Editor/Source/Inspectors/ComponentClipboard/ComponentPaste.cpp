#include "Inspectors/ComponentClipboard/ComponentPaste.h"

#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Inspectors/ComponentClipboard/PastedGround.h"
#include "Inspectors/SavedComponentSettings/ComponentSettings.h"
#include "Inspectors/SavedComponentSettings/UnreadTexts.h"
#include "Types/StringUtils.h"
#include "UndoRedo/EntityComponentsEdit.h"
#include "UndoRedo/UndoCompoundScope.h"

#include <algorithm>
#include <iterator>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
// Writes the settings of `component` to `entity`. Adds the files that it did not take to `ground`, the names of the
// fields that name nothing here to `fieldsLeftOut`, and the unread texts that it replaced to `replacedTexts`.
bool WriteComponent(ECS::World& world, ECS::EntityHandle entity, const PastedComponent& component,
                    Scene::ISceneAssetResolver* assets, PastedGround& ground, std::vector<std::string>& fieldsLeftOut,
                    std::vector<std::string>& replacedTexts, std::string& outError)
{
    UnreadTexts unread(world, entity, component.TypeId);
    const bool isAdded = !world.HasComponent(entity, component.TypeId);
    std::vector<std::uint8_t> values = component.Bytes;
    std::ranges::move(LeaveOutWhatIsNotHere(world, entity, component.TypeId, component.Origin, values),
                      std::back_inserter(fieldsLeftOut));
    std::vector<std::pair<GUID, AssetType>> filesLeftOut;
    if (!WriteComponentSettings(world, entity, component.TypeId, values, assets, outError, &filesLeftOut))
        return false;
    for (const auto& [file, type] : filesLeftOut)
        ground.AddLeftOut(component.TypeId, file, type, isAdded);
    component.Spline.WriteTo(world, entity);
    unread.EndReplaced(replacedTexts);
    return true;
}

// What a paste left out, for the user. Empty when it left nothing out.
std::string NoticeOf(const PastedGround& ground, const std::vector<std::string>& fieldsLeftOut)
{
    std::string notice = ground.Notice();
    if (fieldsLeftOut.empty())
        return notice;
    if (!notice.empty())
        notice += ' ';
    return notice + "Not pasted: " + Join(fieldsLeftOut, ", ") +
           ". The copy names an object or a mesh that is not in this scene. Set it by hand.";
}
} // namespace

ComponentPasteResult CommitComponentPaste(ECS::World& world, UndoRedoService* undo,
                                          EditorChangeNotifications* notifications, ECS::EntityHandle entity,
                                          const std::string& label, const std::vector<PastedComponent>& components,
                                          Scene::ISceneAssetResolver* assets, const SceneDocumentManager* document)
{
    ComponentPasteResult result;
    PastedGround ground;
    std::vector<std::string> fieldsLeftOut;
    std::vector<std::string> replacedTexts;
    std::string error;
    std::vector<ECS::ComponentTypeId> types;
    for (const PastedComponent& component : components)
        types.push_back(component.TypeId);
    const auto paste = [&]
    {
        const auto write = [&](const PastedComponent& component)
        { return WriteComponent(world, entity, component, assets, ground, fieldsLeftOut, replacedTexts, error); };
        if (!std::ranges::all_of(components, write))
            return false;
        // After the last component: a paste that fails leaves no ground behind that needs a save.
        ground.Place(world, entity, document);
        return true;
    };
    const UndoCompoundScope step(undo, label);
    result.Pasted = CommitAnnouncedComponentsEdit(world, entity, undo, notifications, label, types, paste);
    if (result.Pasted && undo)
        ground.CommitUndoMark(world, entity, *undo);
    result.Notice = result.Pasted ? NoticeOf(ground, fieldsLeftOut) : "Nothing is pasted. " + error;
    if (result.Pasted)
        result.ReplacedTexts = UnreadTexts::Notice(replacedTexts);
    return result;
}

} // namespace GameEngine::Editor
