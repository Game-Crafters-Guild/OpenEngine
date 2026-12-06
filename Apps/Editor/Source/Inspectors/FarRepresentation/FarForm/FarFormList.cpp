#include "Inspectors/FarRepresentation/FarForm/FarFormList.h"

#include "Inspectors/FarRepresentation/FarForm/FarFormStatusView.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Logger/Logger.h"
#include "UI/ControlLayoutLoader.h"
#include "UI/Controls/Label.h"

#include <array>
#include <memory>
#include <string_view>
#include <utility>

namespace GameEngine::Editor
{

namespace
{
constexpr const char* kLayoutAssetPath = "UI/inspectors/FarFormList/FarFormList.uxml";
constexpr const char* kStyleAssetPath = "UI/inspectors/FarFormList/FarFormList.css";
constexpr std::string_view kCountId = "far-form-list-count";
constexpr std::string_view kNoticesId = "far-form-list-notices";
constexpr std::string_view kRowsId = "far-form-list-rows";
constexpr std::string_view kViewId = "far-form-list-view";
constexpr std::array<std::string_view, 4> kRequiredIds = {kCountId, kNoticesId, kRowsId, kViewId};
} // namespace

FarFormList::FarFormList(const Content& content, std::function<void(std::size_t)> onSelect,
                         std::function<void(std::size_t)> onNotice, std::unique_ptr<FarFormStatusView> view)
{
    RequestSubtreeStyleAssetPath(kStyleAssetPath, "editor");
    std::unique_ptr<UIElement> body = ControlLayoutLoader::Load(kLayoutAssetPath, kRequiredIds);
    if (!body)
        return;
    auto* count = dynamic_cast<Label*>(body->FindById(HashStringId(kCountId)));
    UIElement* notices = body->FindById(HashStringId(kNoticesId));
    UIElement* rows = body->FindById(HashStringId(kRowsId));
    UIElement* viewSlot = body->FindById(HashStringId(kViewId));
    if (!count)
    {
        Logger::Log::Error("FarFormList: {} needs the Label '{}'.", kLayoutAssetPath, kCountId);
        return;
    }
    count->SetText(content.Count);
    count->SetTooltip(content.CountTooltip);
    for (std::size_t index = 0; index < content.Notices.size(); ++index)
    {
        const Notice& notice = content.Notices[index];
        EditorUI::InspectorNotice* shown = InspectorUI::AddNotice(notices, notice.Text, notice.Kind);
        if (shown && !notice.Action.empty())
            shown->SetAction(notice.Action, notice.ActionTooltip, [onNotice, index] { onNotice(index); });
    }
    for (std::size_t index = 0; index < content.Rows.size(); ++index)
        InspectorUI::AddControl(rows, std::make_unique<FarFormRow>(content.Rows[index], index == content.Selected,
                                                                   [onSelect, index] { onSelect(index); }));
    if (view)
        InspectorUI::AddControl(viewSlot, std::move(view));
    AddChild(std::move(body));
}

} // namespace GameEngine::Editor
