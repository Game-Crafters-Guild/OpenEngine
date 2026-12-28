#pragma once

#include "InspectorRegistry.h"
#include "Inspectors/MaterialInspector.h"
#include "UI/UIElement.h"
#include "UI/UiPostHandle.h"

#include <filesystem>
#include <functional>

namespace GameEngine
{

class MaterialAsset;

namespace Editor
{
class UndoRedoService;
}

/// A built material inspector, known by its material. BuildMaterialInspectorUI adds one, hidden, to
/// the inspector it builds; it is listed under its material for as long as that build lives. Undo
/// and redo of a material step rebuild every listed inspector of the material, and an edit rebuilds the
/// one that it was made in, or every one when that is gone (a color pick).
class LiveMaterialInspector final : public UIElement
{
  public:
    /// What BuildMaterialInspectorUI takes besides the material and the root, kept for the rebuild.
    struct Rebuild
    {
        OpenColorPickerWindowFn OpenPicker;
        std::function<void(const std::filesystem::path&)> PingAsset;
        Editor::UndoRedoService* Undo = nullptr;
        bool InlineEmbed = false;
        OpenAssetFn OpenAsset;
        std::function<void(const std::filesystem::path&)> PingAssetPreserveInspector;
    };

    /// Lists `inspector`, the root the inspector of `material` was built into. UI thread.
    LiveMaterialInspector(MaterialAsset* material, UIElement* inspector, Rebuild rebuild);
    /// Leaves the list. UI thread.
    ~LiveMaterialInspector() override;

    LiveMaterialInspector(const LiveMaterialInspector&) = delete;
    LiveMaterialInspector& operator=(const LiveMaterialInspector&) = delete;

    /// Posts the rebuild of the listed inspector `only` for `material`, or of every listed inspector of
    /// `material` when `only` is null. Each keeps what it was built with, such as its undo service. UI
    /// thread: an inspector destroyed before the post is drained is skipped.
    static void RebuildAll(MaterialAsset* material, const UIElement* only = nullptr);
    /// The undo service that the listed inspector `inspector` was built with, or null.
    static Editor::UndoRedoService* UndoOf(const UIElement* inspector);

  private:
    MaterialAsset* m_Material = nullptr;
    UIElement* m_Inspector = nullptr;
    UI::UiPostHandle m_InspectorPost;
    Rebuild m_Rebuild;
};

} // namespace GameEngine
