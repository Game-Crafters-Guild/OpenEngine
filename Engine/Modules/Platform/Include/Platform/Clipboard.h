#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace GameEngine {
namespace Platform {

// Clipboard utilities (requires GLFW to be initialized)

// Get the current clipboard text content.
// Returns an empty string if clipboard is empty or doesn't contain text.
std::string GetClipboardText();

// Set the clipboard text content.
// utf8: The text to copy to clipboard (UTF-8 encoded). Pass nullptr or empty string to clear.
void SetClipboardText(const char* utf8);

/// What ReadClipboardImage found on the clipboard.
enum class ClipboardImageStatus : uint8_t
{
    /// The clipboard holds no image, or another program holds the clipboard open.
    None,
    /// ClipboardImage::File holds the image.
    Image,
    /// The clipboard holds an image in a form that this does not read: a compressed bitmap, or a
    /// header that claims more data than the clipboard holds.
    Unreadable,
    /// The clipboard's image is larger than the limit the caller gave; nothing was copied.
    TooLarge,
    /// This platform does not read images from the clipboard: only Windows does.
    NotSupported,
};

/// An image read from the clipboard (ReadClipboardImage).
struct ClipboardImage
{
    ClipboardImageStatus Status = ClipboardImageStatus::None;
    /// The image as the bytes of an image file: the PNG file that the copying program put on the
    /// clipboard, else the clipboard's bitmap as a BMP file. Empty unless Status is Image. Another
    /// program wrote these bytes: decode them only with the Image module's decoders, which check them.
    std::vector<uint8_t> File;
};

/// Reads the image on the clipboard without decoding it. Image data larger than `maxBytes` is not
/// copied (ClipboardImageStatus::TooLarge). Call it on the thread that handles the window's events.
ClipboardImage ReadClipboardImage(std::size_t maxBytes);

} // namespace Platform
} // namespace GameEngine
