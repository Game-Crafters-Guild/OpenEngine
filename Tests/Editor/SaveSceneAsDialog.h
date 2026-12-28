#pragma once

#include "Panels/SaveSceneAsModal.h"
#include "Types/PathUtils.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/TextField.h"
#include "UI/UIElement.h"

#include <gtest/gtest.h>

#include <filesystem>

namespace GameEngine::EditorTesting
{
/// Saves as `scene` in the open Save As dialog below `root`, and answers that a file with this name is replaced.
inline void SaveInTheDialog(UIElement& root, const std::filesystem::path& scene)
{
    SaveSceneAsModal* dialog = nullptr;
    for (const auto& child : root.GetChildren())
        if (auto* saveAs = dynamic_cast<SaveSceneAsModal*>(child.get()))
            dialog = saveAs;
    ASSERT_NE(dialog, nullptr);
    dialog->Show(scene.parent_path());
    auto* name = dynamic_cast<TextField*>(dialog->FindById("save-scene-as-name"_sid));
    auto* save = dynamic_cast<Button*>(dialog->FindById("save-scene-as-save"_sid));
    ASSERT_TRUE(name && save);
    const bool replaces = std::filesystem::exists(scene);
    name->SetValue(PathToUtf8(scene.stem()));
    save->TriggerClick();
    if (!replaces)
        return;
    ASSERT_EQ(save->GetText(), "Overwrite");
    save->TriggerClick();
}
} // namespace GameEngine::EditorTesting
