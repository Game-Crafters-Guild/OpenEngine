#pragma once

#include "UI/Interaction/DropTarget.h"
#include "UI/UIElement.h"

#include <filesystem>
#include <functional>
#include <span>

namespace GameEngine
{
class PromptFileStrip;

/// A drop target of the prompt area (`<PromptFileDropZone>` in PromptPanel.uxml: the input row and the file
/// strip's scroller): it hands dragged paths on. A drag that holds no file and no folder is refused with the reason.
class PromptFileDropZone final : public UIElement, public UI::Interaction::IDropTarget
{
public:
    using FilesDropped = std::function<void(std::span<const std::filesystem::path>)>;

    /// Makes `input` and `stripZone` one drop area for `strip`: a drop on either adds its paths to `strip`, and
    /// while a drag that can be dropped is over either, both zones and the strip show the drop frame.
    static void JoinDropArea(PromptFileDropZone& input, PromptFileDropZone& stripZone, PromptFileStrip& strip);

    /// Receives every path of each drop, files and folders.
    void SetOnFilesDropped(FilesDropped onFilesDropped);
    /// Shows or hides the drop frame (the `prompt-files-drop-allowed` class).
    void ShowDropFrame(bool shown);

    bool AcceptsPayload(UI::Interaction::PayloadTypeId typeId) const override;
    bool HitTestDropTarget(float x, float y, UI::Interaction::DropHit& out) const override;
    UI::Interaction::DropFeedback CanDrop(const UI::Interaction::DropRequest& request) const override;
    void PerformDrop(const UI::Interaction::DropRequest& request) override;
    void SetDropPreview(const UI::Interaction::DropPreviewState& state) override;

private:
    // Shows or hides the frame on this zone and on the other parts of its drop area (JoinDropArea).
    void ShowAreaFrame(bool shown);

    FilesDropped m_OnFilesDropped;
    // The other zone and the strip of the drop area (JoinDropArea); null for a zone on its own.
    PromptFileDropZone* m_JoinedZone = nullptr;
    PromptFileStrip* m_Strip = nullptr;
};

} // namespace GameEngine
