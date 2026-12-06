#pragma once

#include "PromptFiles/PromptFile.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>

namespace GameEngine
{
struct ProviderCapabilities;

/// A picked file read for a prompt, or why it was not added (PromptFiles::Load).
struct PromptFileLoad
{
    std::optional<PromptFile> File;
    /// Why the file was not added, with its name and the fix; empty when File is set.
    std::string Refusal;
};

/// The files a prompt carries: images the model sees, and text files sent after the prompt as
/// `<file>` blocks. docs/editor/ai-assistant.mdx documents the limits and the block format.
class PromptFiles
{
public:
    /// The most files one prompt carries.
    static constexpr std::size_t kMaxFiles = 20;
    /// The largest text file, about 16 000 tokens of text.
    static constexpr std::size_t kMaxTextFileBytes = 64 * 1024;
    /// The most text the text files of one prompt hold together.
    static constexpr std::size_t kMaxPromptTextBytes = 256 * 1024;
    /// The most bytes the images of one prompt hold together in the editor's memory: a bound for each
    /// prompt, not for a conversation, and not a limit of any connection.
    static constexpr std::size_t kMaxHeldImageBytes = 256 * 1024 * 1024;
    /// The Claude API's limit for one image, as base64 text: 10 MB in units of 1000.
    static constexpr std::size_t kMaxImageBase64Bytes = 10'000'000;
    /// The largest image file the Claude API takes: base64 writes four characters for each three bytes.
    static constexpr std::size_t kMaxImageBytes = kMaxImageBase64Bytes / 4 * 3;
    /// The longest side of an image in pixels that the Claude API takes.
    static constexpr uint32_t kMaxImageSide = 8000;
    /// The most image data a paste reads from the clipboard: room for a bitmap of kMaxImageSide
    /// pixels on each side at 4 bytes a pixel, with its headers and color table.
    static constexpr std::size_t kMaxClipboardImageBytes = 256 * 1024 * 1024;
    static_assert(kMaxClipboardImageBytes >= std::size_t{kMaxImageSide} * kMaxImageSide * 4 + 4 * 1024,
                  "the largest bitmap a prompt takes fits");

    /// The file name of `path` as UTF-8; nullopt when the path is not valid text.
    static std::optional<std::string> NameOf(const std::filesystem::path& path);
    /// Why a file whose name NameOf cannot spell is not added, with the fix.
    static std::string NameRefusal();

    /// Reads `path` as a PNG, JPEG or GIF image or as UTF-8 text, or refuses it with the fix; call it off the UI thread.
    /// A folder in the project becomes a Folder entry with nothing in it read; a folder outside the project is refused.
    /// BlockPath is relative to `projectRoot`; the path on disk is never sent.
    static PromptFileLoad Load(const std::filesystem::path& path, const std::filesystem::path& projectRoot);

    /// The image named `name` in `file`, an image file read from the clipboard, or its refusal with the fix:
    /// a PNG, JPEG or GIF as it is, any other decodable image as PNG. As for a picked image, the connection
    /// decides the Claude API's limits (ImageRefusal); a bitmap is decoded only when its pixels fit
    /// kMaxHeldImageBytes. BlockPath stays empty. Call it off the UI thread.
    static PromptFileLoad FromClipboard(std::string name, std::span<const uint8_t> file);

    /// Why `file` cannot join a prompt whose files of its kind hold `presentBytes`: the text files
    /// together would pass kMaxPromptTextBytes, or the images kMaxHeldImageBytes. Empty when it can join.
    static std::string JoinRefusal(std::size_t presentBytes, const PromptFile& file);

    /// How many of `files` are of `kind`.
    static std::size_t Count(std::span<const PromptFile> files, PromptFileKind kind);

    /// The provider receives `image` as image bytes, so the Claude API's limits apply to it; false
    /// for an image of the project over a connection that opens it itself.
    static bool SentAsBytes(const PromptFile& image, const ProviderCapabilities& connection);
    /// Why `image` cannot go over `connection`, with its name and the fix: the connection sends no
    /// images, or the image passes kMaxImageBytes or kMaxImageSide while it goes as bytes. Empty when it can.
    static std::string ImageRefusal(const PromptFile& image, const ProviderCapabilities& connection);
    /// The first ImageRefusal of the images in `files`; empty when every image can go.
    static std::string SendRefusal(std::span<const PromptFile> files, const ProviderCapabilities& connection);

    /// Why a prompt with `folders` folders cannot be sent over a connection that cannot read the
    /// project's files (ProviderCapabilities::ReadsProjectFiles), with the fix. Empty when it can.
    static std::string FoldersSendRefusal(std::size_t folders, bool readsProjectFiles);

    /// Why the image of the project `image` cannot be opened in place by a program that runs in
    /// `projectRoot`, with its name and the fix: its file is gone or cannot be read, or it does not
    /// hold the bytes read when the image was added. Empty when it holds them; call it off the UI thread.
    static std::string ProjectImageRefusal(const PromptFile& image, const std::filesystem::path& projectRoot);

    /// What a turn sends after its prompt, in the order of `files`: the `<file name="…" path="…">`
    /// block of each text file and the `<folder name="…" path="…" />` tag of each folder, escaped
    /// as XML so that no text can close its block.
    static std::string Blocks(std::span<const PromptFile> files);

    /// The `<image name="…" path="…" />` tag that names `image` to the model, escaped as XML and
    /// with the path rule of Blocks; an image pasted from the clipboard has no path, and its tag
    /// says `source="clipboard"` in its place. A turn sends it as a text block just before the image,
    /// or alone for an image the connection opens itself.
    static std::string ImageTag(const PromptFile& image);
};

} // namespace GameEngine
