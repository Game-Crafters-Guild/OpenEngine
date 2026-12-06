#include "PromptFiles/PromptFileDropZone.h"

#include "PromptFiles/PromptFileStrip.h"

#include "Editor/DragDropPayloads.h"
#include "UI/Registration/ElementRegistration.h"

#include <algorithm>
#include <memory>
#include <system_error>
#include <utility>
#include <vector>

namespace GameEngine
{
namespace
{
constexpr const char* kDropAllowedClass = "prompt-files-drop-allowed";

auto s_PromptFileDropZoneRegistration = UIRegistration::RegisterWithFactory<PromptFileDropZone>(
    "PromptFileDropZone", []() { return std::make_unique<PromptFileDropZone>(); });

// The dragged paths; null when the drag holds none.
const std::vector<std::filesystem::path>* DraggedPaths(const UI::Interaction::DropRequest& request)
{
    const auto* payload = request.payload.TryGet<Editor::AssetPathsDragPayload>();
    return payload ? &payload->paths : nullptr;
}

bool HoldsAFileOrAFolder(const UI::Interaction::DropRequest& request)
{
    const std::vector<std::filesystem::path>* paths = DraggedPaths(request);
    if (!paths)
        return false;
    return std::any_of(paths->begin(), paths->end(),
                       [](const std::filesystem::path& path)
                       {
                           std::error_code error;
                           return std::filesystem::is_regular_file(path, error) ||
                                  std::filesystem::is_directory(path, error);
                       });
}
} // namespace

void PromptFileDropZone::JoinDropArea(PromptFileDropZone& input, PromptFileDropZone& stripZone, PromptFileStrip& strip)
{
    const auto add = [&strip](std::span<const std::filesystem::path> paths) { strip.Add(paths); };
    input.SetOnFilesDropped(add);
    stripZone.SetOnFilesDropped(add);
    input.m_JoinedZone = &stripZone;
    input.m_Strip = &strip;
    stripZone.m_JoinedZone = &input;
    stripZone.m_Strip = &strip;
}

void PromptFileDropZone::SetOnFilesDropped(FilesDropped onFilesDropped)
{
    m_OnFilesDropped = std::move(onFilesDropped);
}

void PromptFileDropZone::ShowDropFrame(bool shown)
{
    if (shown)
        AddClass(kDropAllowedClass);
    else
        RemoveClass(kDropAllowedClass);
}

bool PromptFileDropZone::AcceptsPayload(UI::Interaction::PayloadTypeId typeId) const
{
    return typeId == UI::Interaction::GetPayloadTypeId<Editor::AssetPathsDragPayload>();
}

bool PromptFileDropZone::HitTestDropTarget(float x, float y, UI::Interaction::DropHit& out) const
{
    if (!ContainsPoint(x, y))
        return false;
    out.TargetId = 0;
    out.Location = UI::Interaction::DropLocation::OnItem;
    return true;
}

UI::Interaction::DropFeedback PromptFileDropZone::CanDrop(const UI::Interaction::DropRequest& request) const
{
    if (!HoldsAFileOrAFolder(request))
        return {false, "Drop files or folders here to add them to the prompt"};
    return {true, "Add to the prompt"};
}

void PromptFileDropZone::PerformDrop(const UI::Interaction::DropRequest& request)
{
    const std::vector<std::filesystem::path>* paths = DraggedPaths(request);
    if (paths && !paths->empty() && m_OnFilesDropped)
        m_OnFilesDropped(*paths);
}

void PromptFileDropZone::SetDropPreview(const UI::Interaction::DropPreviewState& state)
{
    ShowAreaFrame(state.Visible && state.Allowed);
}

void PromptFileDropZone::ShowAreaFrame(bool shown)
{
    ShowDropFrame(shown);
    if (m_JoinedZone)
        m_JoinedZone->ShowDropFrame(shown);
    if (m_Strip)
        m_Strip->ShowDropFrame(shown);
}

} // namespace GameEngine
