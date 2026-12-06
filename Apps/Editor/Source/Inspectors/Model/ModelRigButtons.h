#pragma once

#include "Inspectors/Model/ModelRigFile.h"
#include "UI/UIElement.h"

#include <functional>

namespace GameEngine::Editor
{

/// The Rig tab's Edit rig and Use automatic rig buttons. The layout is
/// UI/inspectors/ModelInspector/ModelRigButtons.uxml.
class ModelRigButtons final : public UIElement
{
  public:
    /// Shows the buttons that `state` allows. Edit rig is inactive, with the reason as its tooltip, when the model
    /// has no rig to save (`hasRig` false) or when its rig file is missing.
    ModelRigButtons(ModelRigFile::State state, bool hasRig, std::function<void()> onEditRig,
                    std::function<void()> onUseAutomaticRig);

  private:
    /// The tooltip of Edit rig, or of the reason it is inactive.
    static const char* EditRigTooltip(ModelRigFile::State state, bool hasRig);
};

} // namespace GameEngine::Editor
