#include "Inspectors/BoneSocket/BoneSocketAuthoringPose.h"

#include "Inspectors/InspectorDragHelpers.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Logger/Logger.h"
#include "Types/FormatNumber.h"
#include "Types/ParseNumber.h"
#include "UI/ControlLayoutLoader.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Slider.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/StyleUtil.h"

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace GameEngine::Editor
{

namespace
{

constexpr const char* kLayoutAssetPath = "UI/inspectors/BoneSocketAuthoringPose/BoneSocketAuthoringPose.uxml";
constexpr std::string_view kLabelId = "bone-socket-pose-label";
constexpr std::string_view kDropdownId = "bone-socket-pose-dropdown";
constexpr std::string_view kTimeRowId = "bone-socket-pose-time-row";
constexpr std::string_view kTimeLabelId = "bone-socket-pose-time-label";
constexpr std::string_view kTimeId = "bone-socket-pose-time";
constexpr std::string_view kTimeValueId = "bone-socket-pose-time-value";
constexpr std::array<std::string_view, 6> kRequiredIds = {kLabelId,     kDropdownId, kTimeRowId,
                                                          kTimeLabelId, kTimeId,     kTimeValueId};
// The time reads to a hundredth of a second, with a steady width while it is dragged.
constexpr int kTimeDecimals = 2;

constexpr const char* kBindValue = "bind";

constexpr const char* kPoseTooltip =
    "The pose the character shows while you place this socket. Bind pose: the pose the model was skinned in. A clip: "
    "the character holds the clip at the time below. The scene does not save it.";
constexpr const char* kTimeTooltip = "The time into the clip, in seconds, that the character holds.";

} // namespace

std::unique_ptr<BoneSocketAuthoringPose> BoneSocketAuthoringPose::Create(BoneSocketPosePreview preview,
                                                                         std::vector<BoneSocketPosePreview::Clip> clips,
                                                                         WorldFn world)
{
    std::unique_ptr<UIElement> root = ControlLayoutLoader::Load(kLayoutAssetPath, kRequiredIds);
    if (!root)
        return nullptr;
    if (!dynamic_cast<BoneSocketAuthoringPose*>(root.get()))
    {
        Logger::Log::Error("BoneSocketAuthoringPose: {} has no BoneSocketAuthoringPose root, so the socket has no "
                           "Preview Pose.",
                           kLayoutAssetPath);
        return nullptr;
    }
    std::unique_ptr<BoneSocketAuthoringPose> pose(static_cast<BoneSocketAuthoringPose*>(root.release()));
    pose->m_Preview = preview;
    pose->m_Clips = std::move(clips);
    pose->m_World = std::move(world);
    if (!pose->BindParts())
        return nullptr;
    pose->Refresh();
    return pose;
}

bool BoneSocketAuthoringPose::BindParts()
{
    auto* label = dynamic_cast<Label*>(FindById(HashStringId(kLabelId)));
    auto* timeLabel = dynamic_cast<Label*>(FindById(HashStringId(kTimeLabelId)));
    m_Dropdown = dynamic_cast<Dropdown*>(FindById(HashStringId(kDropdownId)));
    m_TimeRow = FindById(HashStringId(kTimeRowId));
    m_Time = dynamic_cast<Slider*>(FindById(HashStringId(kTimeId)));
    m_TimeValue = dynamic_cast<Label*>(FindById(HashStringId(kTimeValueId)));
    if (!label || !timeLabel || !m_Dropdown || !m_Time || !m_TimeValue)
    {
        Logger::Log::Error("BoneSocketAuthoringPose: {} needs a Label '{}', a Dropdown '{}', a Label '{}', a Slider '{}' "
                           "and a Label '{}'.",
                           kLayoutAssetPath, kLabelId, kDropdownId, kTimeLabelId, kTimeId, kTimeValueId);
        return false;
    }

    label->SetTooltip(kPoseTooltip);
    timeLabel->SetTooltip(kTimeTooltip);
    std::vector<Dropdown::Option> options;
    options.push_back({kBindValue, "Bind pose"});
    for (size_t i = 0; i < m_Clips.size(); ++i)
        options.push_back({std::to_string(i), m_Clips[i].Name});
    m_Dropdown->SetOptions(options, 0);
    m_Dropdown->SetNoSelectionText("Another clip");
    m_Dropdown->SetOnValueChanged([this](const std::string& value) { Pick(value); });

    InspectorDrag::ApplyInspectorSliderTrackInset(m_Time);
    m_Time->SetMin(0.0f);
    m_Time->SetStep(0.0f);
    m_Time->SetShowValueBubble(true);
    m_Time->SetOnValueChanging([this](float seconds) {
        m_Dragging = true;
        MoveTime(seconds);
    });
    m_Time->SetOnValueChanged([this](float seconds) {
        m_Dragging = false;
        MoveTime(seconds);
    });
    return true;
}

void BoneSocketAuthoringPose::Refresh()
{
    ECS::World* world = m_World ? m_World() : nullptr;
    if (world && m_Dropdown)
        ShowPose(*world);
}

void BoneSocketAuthoringPose::Disable(const char* reason)
{
    if (!m_Dropdown)
        return;
    InspectorUI::DisableRowOfControl(m_Dropdown, reason);
    InspectorUI::DisableRowOfControl(m_Time, reason);
}

void BoneSocketAuthoringPose::ShowPose(ECS::World& world)
{
    const GUID shown = m_Preview.ShownClip();
    int selected = shown.IsNull() ? 0 : -1;
    for (size_t i = 0; i < m_Clips.size() && selected < 0; ++i)
    {
        if (m_Clips[i].Guid == shown)
            selected = static_cast<int>(i) + 1;
    }
    m_Dropdown->SetSelectedIndexWithoutNotify(selected);
    UIUtil::SetShown(*m_TimeRow, !shown.IsNull());
    if (shown.IsNull() || m_Dragging)
        return;
    m_Time->SetMax(m_Preview.ShownDuration());
    const float seconds = m_Preview.ShownTime(world);
    m_Time->SetValueWithoutNotify(seconds);
    ShowTime(seconds);
}

void BoneSocketAuthoringPose::ShowTime(float seconds)
{
    m_TimeValue->SetText(FormatFixedPlaces(seconds, kTimeDecimals) + " s");
}

void BoneSocketAuthoringPose::Pick(const std::string& value)
{
    ECS::World* world = m_World ? m_World() : nullptr;
    if (!world)
        return;
    const std::optional<uint64_t> index = value == kBindValue ? std::optional<uint64_t>{} : ParseUnsigned(value);
    if (index && *index < m_Clips.size())
        m_Preview.ShowClipAt(*world, m_Clips[static_cast<size_t>(*index)].Guid, 0.0f);
    else
        m_Preview.ShowBindPose(*world);
    // A clip that does not resolve leaves the pose as it was, and the dropdown shows that pose.
    ShowPose(*world);
}

void BoneSocketAuthoringPose::MoveTime(float seconds)
{
    ShowTime(seconds);
    if (ECS::World* world = m_World ? m_World() : nullptr)
        m_Preview.SetTime(*world, seconds);
}

} // namespace GameEngine::Editor

namespace RegisterBoneSocketAuthoringPose
{
static auto s_RegisterBoneSocketAuthoringPose =
    GameEngine::UIRegistration::RegisterWithFactory<GameEngine::Editor::BoneSocketAuthoringPose>(
        "BoneSocketAuthoringPose", []() { return std::make_unique<GameEngine::Editor::BoneSocketAuthoringPose>(); });
}
