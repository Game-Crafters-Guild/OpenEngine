#pragma once

#include <cstdint>
#include <filesystem>

namespace GameEngine
{
class IThumbnailProvider;
class UIElement;

namespace Editor
{

/// EditorAssetActions::ShowThumbnail over `thumbnails`: `asset`'s thumbnail as `element`'s background,
/// drawn for window `windowId`. UI thread.
void ShowThumbnail(IThumbnailProvider& thumbnails, uint64_t windowId, UIElement& element,
                   const std::filesystem::path& asset, int sizePx);

/// EditorAssetActions::ShowImage over `thumbnails`: `image` at about its display size as `element`'s
/// background. UI thread.
void ShowImage(IThumbnailProvider& thumbnails, UIElement& element, const std::filesystem::path& image);

} // namespace Editor
} // namespace GameEngine
