#include "Platform/Clipboard.h"

#include "ClipboardBitmap.h"

#include <windows.h>

#include <cstring>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace GameEngine::Platform
{
namespace
{
// The registered clipboard format under which programs put a whole PNG file.
constexpr const wchar_t* kPngFormatName = L"PNG";
// The bitmap forms, in the order they are tried: the V5 form keeps an alpha mask that the plain form can lose.
constexpr UINT kBitmapFormats[] = {CF_DIBV5, CF_DIB};

// Holds the clipboard open for this process until the scope ends, a throw included.
class OpenedClipboard
{
public:
    OpenedClipboard()
        : m_Open(::OpenClipboard(nullptr) != FALSE)
    {
    }
    ~OpenedClipboard()
    {
        if (m_Open)
            ::CloseClipboard();
    }
    OpenedClipboard(const OpenedClipboard&) = delete;
    OpenedClipboard& operator=(const OpenedClipboard&) = delete;

    bool IsOpen() const { return m_Open; }

private:
    bool m_Open = false;
};

// The data of `format` on the open clipboard, after `headerRoom` bytes of room. The size is checked
// against `maxBytes`, and the copy allocated, before the data is locked.
ClipboardImage CopyFormat(UINT format, std::size_t headerRoom, std::size_t maxBytes)
{
    ClipboardImage image;
    HANDLE data = ::GetClipboardData(format);
    if (!data)
        return image;
    const SIZE_T size = ::GlobalSize(data);
    if (size == 0)
        return image;
    if (size > maxBytes || headerRoom > maxBytes - size)
    {
        image.Status = ClipboardImageStatus::TooLarge;
        return image;
    }
    std::vector<uint8_t> file(headerRoom + size);
    const void* bytes = ::GlobalLock(data);
    if (!bytes)
        return image;
    const std::unique_ptr<void, decltype(&::GlobalUnlock)> unlock(data, &::GlobalUnlock);
    std::memcpy(file.data() + headerRoom, bytes, size);
    image.File = std::move(file);
    image.Status = ClipboardImageStatus::Image;
    return image;
}

// The clipboard's bitmap in `format` as a BMP file; None when the format gives no data.
ClipboardImage CopyBitmap(UINT format, std::size_t maxBytes)
{
    ClipboardImage image = CopyFormat(format, kBmpFileHeaderBytes, maxBytes);
    if (image.Status == ClipboardImageStatus::Image && !WriteBmpFileHeader(std::span<uint8_t>(image.File)))
        return {ClipboardImageStatus::Unreadable, {}};
    return image;
}

// The image on the open clipboard, in the first form that gives one: the PNG file a program put there,
// the V5 bitmap, then the plain bitmap the system makes from any other. A form that gives no data, or an
// unreadable bitmap, passes to the next; the last refusal is the answer when no form gives an image.
ClipboardImage ReadOpenClipboard(std::size_t maxBytes)
{
    ClipboardImage answer;
    const UINT png = ::RegisterClipboardFormatW(kPngFormatName);
    if (png != 0 && ::IsClipboardFormatAvailable(png))
    {
        answer = CopyFormat(png, 0, maxBytes);
        if (answer.Status != ClipboardImageStatus::None)
            return answer;
    }
    for (const UINT bitmap : kBitmapFormats)
    {
        if (!::IsClipboardFormatAvailable(bitmap))
            continue;
        ClipboardImage image = CopyBitmap(bitmap, maxBytes);
        if (image.Status == ClipboardImageStatus::Image || image.Status == ClipboardImageStatus::TooLarge)
            return image;
        if (image.Status == ClipboardImageStatus::Unreadable)
            answer = std::move(image);
    }
    return answer;
}
} // namespace

ClipboardImage ReadClipboardImage(std::size_t maxBytes)
{
    // A clipboard that another program holds open reads as empty, as a text read does.
    const OpenedClipboard clipboard;
    if (!clipboard.IsOpen())
        return {};
    return ReadOpenClipboard(maxBytes);
}

} // namespace GameEngine::Platform
