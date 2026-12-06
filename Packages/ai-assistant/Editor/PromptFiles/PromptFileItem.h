#pragma once

#include "PromptFiles/PromptFile.h"

#include "UI/UIElement.h"

#include <filesystem>
#include <functional>
#include <optional>
#include <string>

namespace GameEngine
{
class UIManager;

/// What one item of the prompt's file strip shows.
struct PromptFileItemLook
{
    std::string Name;
    /// What the file is, or that it is being read; a folder's path in the project.
    std::string Detail;
    /// The file or folder on disk: the file's asset type picks its icon, and an image shows its thumbnail.
    std::filesystem::path Source;
    /// Empty while the file is being read.
    std::optional<PromptFileKind> Kind;
    /// A folder's path in the project, for its tooltip.
    std::string Path;
    /// Why the selected connection cannot use this entry, first in the tooltip; the item shows the
    /// warning mark. Empty when the connection can use it.
    std::string Warning;
};

/// One file or folder in the prompt's file strip (PromptFileItem.uxml): its icon, its name, what it is,
/// and a button that removes it. The icon is an image's thumbnail, or the editor's glyph for a folder or
/// for the file's asset type. A file's tooltip is its name; a folder's is PromptFileTooltip.uxml.
/// The strip builds one per file and rebuilds them when its files or its connection change.
class PromptFileItem final : public UIElement
{
public:
    /// `remove` runs when the user presses the remove button.
    PromptFileItem(PromptFileItemLook look, std::function<void()> remove);

    /// Instantiates the layout; false, with an error logged, when the package's assets are missing.
    bool Build(UIManager& ui);
    /// Asks the editor's thumbnail service for an image's picture. Call it once the item is in the UI
    /// tree: the answer can come at once, and it reaches the item through the item's UI thread.
    void RequestThumbnail();

private:
    // Gives `icon` its look: an image's placeholder (RequestThumbnail brings the picture), else the glyph
    // of a folder or of the file's asset type.
    void ShowIcon(UIElement& icon);
    // Fills a folder's tooltip (PromptFileTooltip.uxml): the warning, what is sent, the name and the path.
    void BindFolderTooltip(UIElement& tooltip) const;

    PromptFileItemLook m_Look;
    std::function<void()> m_Remove;
    // The icon of an image's item, which shows its thumbnail; null for any other item.
    UIElement* m_Thumbnail = nullptr;
};

} // namespace GameEngine
