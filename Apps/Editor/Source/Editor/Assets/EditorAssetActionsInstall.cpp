#include "Editor/Assets/EditorAssetActionsInstall.h"

#include "Editor/Assets/EditorAssetActions.h"
#include "Editor/Assets/ElementThumbnails.h"
#include "EditorContextMenu/EditorContextMenu.h"
#include "EditorPanelIds.h"
#include "Panels/AssetView/AssetViewPanel.h"
#include "Thumbnails/IThumbnailProvider.h"
#include "UI/UIElement.h"

#include <string>
#include <utility>

namespace GameEngine::Editor
{

namespace
{

void Preview(const EditorAssetActionsHost& host, const std::filesystem::path& image)
{
    if (!host.AssetView)
        return;
    if (host.Panels)
        host.Panels->ShowOrActivatePanel(host.Window, EditorPanelIds::AssetView);
    host.AssetView->SetAssetPreview(image, true);
}

} // namespace

void InstallEditorAssetActions(EditorAssetActionsHost host)
{
    EditorAssetActions actions;
    if (IThumbnailProvider* thumbnails = host.Thumbnails)
    {
        actions.ShowThumbnail = [thumbnails, windowId = host.ThumbnailWindowId](
                                    UIElement& element, const std::filesystem::path& asset, int sizePx) {
            ShowThumbnail(*thumbnails, windowId, element, asset, sizePx);
        };
        actions.ShowImage = [thumbnails](UIElement& element, const std::filesystem::path& image) {
            ShowImage(*thumbnails, element, image);
        };
    }
    actions.Open = host.Open;
    actions.Preview = [host](const std::filesystem::path& image) { Preview(host, image); };
    actions.ShowInFileManager = &EditorContextMenu::ShowInFileManager;
    actions.CopyPath = &EditorContextMenu::CopyPathToClipboard;
    SetEditorAssetActions(std::move(actions));
}

void UninstallEditorAssetActions()
{
    SetEditorAssetActions({});
}

} // namespace GameEngine::Editor
