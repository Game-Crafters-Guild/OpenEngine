#include "Inspectors/FarRepresentation/FarForm/FarFormRow.h"

#include "Logger/Logger.h"
#include "UI/ControlLayoutLoader.h"
#include "UI/Controls/Label.h"
#include "UI/UIEvents.h"

#include <array>
#include <memory>
#include <string_view>
#include <utility>

namespace GameEngine::Editor
{

namespace
{
constexpr const char* kLayoutAssetPath = "UI/inspectors/FarFormList/FarFormRow.uxml";
constexpr std::string_view kMaterialsId = "far-form-row-materials";
constexpr std::string_view kDetailId = "far-form-row-detail";
constexpr std::string_view kSwitchId = "far-form-row-switch";
constexpr std::string_view kStateId = "far-form-row-state";
constexpr std::array<std::string_view, 4> kRequiredIds = {kMaterialsId, kDetailId, kSwitchId, kStateId};
constexpr const char* kSelectedClass = "far-form-row-selected";
constexpr const char* kSwitchEmptyClass = "far-form-row-switch-empty";
constexpr const char* kDetailSelectedClass = "far-form-row-detail-selected";
// The shared pill's variant for a busy state, and its modifier on a selected row (inspector.css).
constexpr std::string_view kBusyVariant = "state-busy";
constexpr const char* kBusyOnSelectionClass = "state-busy-on-selection";
} // namespace

FarFormRow::FarFormRow(const Content& content, bool selected, std::function<void()> onSelect)
{
    std::unique_ptr<UIElement> body = ControlLayoutLoader::Load(kLayoutAssetPath, kRequiredIds);
    if (!body)
        return;
    auto* materials = dynamic_cast<Label*>(body->FindById(HashStringId(kMaterialsId)));
    auto* detail = dynamic_cast<Label*>(body->FindById(HashStringId(kDetailId)));
    auto* farSwitch = dynamic_cast<Label*>(body->FindById(HashStringId(kSwitchId)));
    auto* state = dynamic_cast<Label*>(body->FindById(HashStringId(kStateId)));
    if (!materials || !detail || !farSwitch || !state)
    {
        Logger::Log::Error("FarFormRow: {} needs the Labels '{}', '{}', '{}' and '{}'.", kLayoutAssetPath,
                           kMaterialsId, kDetailId, kSwitchId, kStateId);
        return;
    }
    materials->SetText(content.Materials);
    detail->SetText(content.Detail);
    farSwitch->SetText(content.Switch);
    if (content.Switch.empty())
        farSwitch->AddClass(kSwitchEmptyClass);
    state->SetText(content.State);
    state->AddClass(content.StateVariant);
    if (selected)
    {
        body->AddClass(kSelectedClass);
        detail->AddClass(kDetailSelectedClass);
        farSwitch->AddClass(kDetailSelectedClass);
        if (content.StateVariant == kBusyVariant)
            state->AddClass(kBusyOnSelectionClass);
    }
    body->SetTooltip(content.Tooltip);
    body->RegisterEventHandler(kEventMouseUp, [onSelect = std::move(onSelect)](UIEvent&) { onSelect(); });
    AddChild(std::move(body));
}

} // namespace GameEngine::Editor
