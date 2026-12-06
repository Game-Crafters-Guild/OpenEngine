#include "PromptFiles/PromptFileItem.h"

#include "AssetCore/AssetTypes.h"
#include "Assets/AssetSearchProvider.h"
#include "Editor/Assets/EditorAssetActions.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Label.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"

#include <utility>

namespace GameEngine
{
namespace
{
constexpr const char* kLayoutAssetPath = "ai-assistant:Editor/UI/controls/PromptFiles/PromptFileItem.uxml";
constexpr const char* kTooltipLayoutAssetPath = "ai-assistant:Editor/UI/controls/PromptFiles/PromptFileTooltip.uxml";
constexpr const char* kStyleAssetPath = "Editor/UI/controls/PromptFiles/PromptFileItem.css";
constexpr const char* kPackageAlias = "ai-assistant";
constexpr const char* kHiddenClass = "hidden";
// The editor's file type glyphs (theme/asset-type-icons.css): this class plus the type's class from
// AssetSearchProvider::GetIconClassForType, or plus kFolderIconClass.
constexpr const char* kTypeIconClass = "asset-type-icon";
constexpr const char* kFolderIconClass = "icon-folder";
constexpr const char* kThumbnailClass = "prompt-file-item-thumbnail";
// Twice the 32 px the thumbnail shows (PromptFileItem.css), for a high-density screen.
constexpr int kThumbnailRequestPx = 64;
// What a folder's tooltip says, whatever the connection.
constexpr const char* kFolderNote = "The editor sends only the path of this folder, not the files in it.";

// Sets the text of the label with `labelClass` in `tooltip`.
void SetLine(UIElement& tooltip, const char* labelClass, const std::string& text)
{
    if (auto* line = dynamic_cast<Label*>(InspectorDrag::FindChildByClass(&tooltip, labelClass)))
        line->SetText(text);
}
} // namespace

PromptFileItem::PromptFileItem(PromptFileItemLook look, std::function<void()> remove)
    : m_Look(std::move(look))
    , m_Remove(std::move(remove))
{
    SetFocusable(false);
    RequestSubtreeStyleAssetPath(kStyleAssetPath, kPackageAlias);
}

bool PromptFileItem::Build(UIManager& ui)
{
    if (!ui.InstantiateLayoutChildrenFromAssetPath(this, kLayoutAssetPath))
    {
        Logger::Log::Error("AI Assistant: {} did not instantiate; check that the package's assets are staged.",
                           kLayoutAssetPath);
        return false;
    }
    UIElement* text = InspectorDrag::FindChildByClass(this, "prompt-file-item-text");
    auto* name = dynamic_cast<Label*>(InspectorDrag::FindChildByClass(text, "prompt-file-item-name"));
    auto* detail = dynamic_cast<Label*>(InspectorDrag::FindChildByClass(text, "prompt-file-item-detail"));
    auto* remove = dynamic_cast<Button*>(InspectorDrag::FindChildByClass(this, "prompt-file-item-remove"));
    UIElement* icon = InspectorDrag::FindChildByClass(this, "prompt-file-item-icon");
    if (!name || !detail || !remove || !icon)
    {
        Logger::Log::Error("AI Assistant: {} is missing one of its controls.", kLayoutAssetPath);
        return false;
    }
    if (!m_Look.Kind)
    {
        AddClass("prompt-file-item-loading");
    }
    else if (*m_Look.Kind == PromptFileKind::Folder)
    {
        AddClass("prompt-file-item-folder");
        detail->AddClass("prompt-file-item-path");
    }
    ShowIcon(*icon);
    if (!m_Look.Warning.empty())
        AddClass("prompt-file-item-warned");
    name->SetText(m_Look.Name);
    detail->SetText(m_Look.Detail);
    // The body's parts carry the item's tooltip, so that it shows wherever the pointer is on it.
    const bool folder = m_Look.Kind == PromptFileKind::Folder;
    for (UIElement* part : {static_cast<UIElement*>(this), text, static_cast<UIElement*>(name),
                            static_cast<UIElement*>(detail)})
    {
        if (folder)
            part->SetTooltipTemplate(kTooltipLayoutAssetPath, [this](UIElement& tooltip) { BindFolderTooltip(tooltip); });
        else
            part->SetTooltip(m_Look.Name);
    }
    remove->SetTooltip("Remove " + m_Look.Name + " from the prompt");
    remove->SetOnClick([this](UIEvent&) { m_Remove(); });
    return true;
}

void PromptFileItem::RequestThumbnail()
{
    if (!m_Thumbnail)
        return;
    // The thumbnail service decodes and downscales the image on a job and caches the copy, so a
    // rebuilt item gets the cached copy. With no service, the item keeps the wait mark.
    if (const auto& show = Editor::GetEditorAssetActions().ShowThumbnail)
        show(*m_Thumbnail, m_Look.Source, kThumbnailRequestPx);
}

void PromptFileItem::ShowIcon(UIElement& icon)
{
    const std::string extension = GetCompoundExtensionFromPath(PathToUtf8(m_Look.Source.filename()));
    const AssetType type = GetAssetTypeFromExtension(extension);
    if (m_Look.Kind == PromptFileKind::Image && type == AssetType::Texture)
    {
        // The wait mark until RequestThumbnail brings the picture.
        icon.AddClass(kThumbnailClass);
        icon.AddClass(Editor::kThumbnailPendingClass);
        m_Thumbnail = &icon;
        return;
    }
    icon.AddClass(kTypeIconClass);
    if (m_Look.Kind == PromptFileKind::Folder)
    {
        icon.AddClass(kFolderIconClass);
        return;
    }
    // An image that the engine does not read as a texture (a GIF) has no picture to show: it keeps the
    // image glyph.
    const AssetType iconType = m_Look.Kind == PromptFileKind::Image ? AssetType::Texture : type;
    icon.AddClass(AssetSearchProvider::GetIconClassForType(iconType));
}

void PromptFileItem::BindFolderTooltip(UIElement& tooltip) const
{
    SetLine(tooltip, "prompt-file-tooltip-warning", m_Look.Warning);
    if (m_Look.Warning.empty())
    {
        if (UIElement* warning = InspectorDrag::FindChildByClass(&tooltip, "prompt-file-tooltip-warning"))
            warning->AddClass(kHiddenClass);
    }
    SetLine(tooltip, "prompt-file-tooltip-note", kFolderNote);
    SetLine(tooltip, "prompt-file-tooltip-name", m_Look.Name);
    SetLine(tooltip, "prompt-file-tooltip-path", m_Look.Path);
}

} // namespace GameEngine
