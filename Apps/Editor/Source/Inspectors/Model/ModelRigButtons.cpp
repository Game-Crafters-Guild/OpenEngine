#include "Inspectors/Model/ModelRigButtons.h"

#include "Logger/Logger.h"
#include "UI/ControlLayoutLoader.h"
#include "UI/Controls/Button.h"
#include "UI/UIEvents.h"

#include <array>
#include <memory>
#include <string_view>
#include <utility>

namespace GameEngine::Editor
{

namespace
{

constexpr const char* kLayoutAssetPath = "UI/inspectors/ModelInspector/ModelRigButtons.uxml";
constexpr const char* kStyleAssetPath = "UI/inspectors/ModelInspector/ModelRigButtons.css";
constexpr std::string_view kEditId = "model-rig-edit";
constexpr std::string_view kAutomaticId = "model-rig-automatic";
constexpr std::array<std::string_view, 2> kRequiredIds = {kEditId, kAutomaticId};

} // namespace

// The tooltip of Edit rig, or of the reason it is inactive.
const char* ModelRigButtons::EditRigTooltip(ModelRigFile::State state, bool hasRig)
{
    switch (state)
    {
    case ModelRigFile::State::Edited:
        return "Opens the model's rig file in the Inspector.";
    case ModelRigFile::State::EditedFileMissing:
        return "The model's rig file is missing. Restore the file, or click Use automatic rig.";
    case ModelRigFile::State::Automatic:
    default:
        return hasRig ? "Saves the model's rig to a file beside the model and opens it in the Inspector. The model "
                        "then uses the rig in that file. Undo returns the model to its automatic rig and keeps the "
                        "file."
                      : "This model has no humanoid rig to edit.";
    }
}

ModelRigButtons::ModelRigButtons(ModelRigFile::State state, bool hasRig, std::function<void()> onEditRig,
                                 std::function<void()> onUseAutomaticRig)
{
    RequestSubtreeStyleAssetPath(kStyleAssetPath, "editor");
    std::unique_ptr<UIElement> body = ControlLayoutLoader::Load(kLayoutAssetPath, kRequiredIds);
    if (!body)
        return;
    auto* edit = dynamic_cast<Button*>(body->FindById(HashStringId(kEditId)));
    auto* automatic = dynamic_cast<Button*>(body->FindById(HashStringId(kAutomaticId)));
    if (!edit || !automatic)
    {
        Logger::Log::Error("ModelRigButtons: {} needs a Button '{}' and a Button '{}'.", kLayoutAssetPath, kEditId,
                           kAutomaticId);
        return;
    }

    edit->SetTooltip(EditRigTooltip(state, hasRig));
    const bool canEdit = state == ModelRigFile::State::Edited || (state == ModelRigFile::State::Automatic && hasRig);
    edit->SetEnabled(canEdit);
    edit->SetOnClick([onEditRig = std::move(onEditRig)](UIEvent&) { onEditRig(); });

    if (state == ModelRigFile::State::Automatic)
    {
        automatic->GetParent()->RemoveChild(automatic);
    }
    else
    {
        automatic->SetTooltip("The model works out its rig from its bone names again. The rig file stays in the "
                              "project.");
        automatic->SetOnClick([onUseAutomaticRig = std::move(onUseAutomaticRig)](UIEvent&) { onUseAutomaticRig(); });
    }
    AddChild(std::move(body));
}

} // namespace GameEngine::Editor
