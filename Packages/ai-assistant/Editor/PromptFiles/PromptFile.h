#pragma once

#include <cstdint>
#include <string>

namespace GameEngine
{

/// How a file picked for a prompt travels to the provider.
enum class PromptFileKind : uint8_t
{
    /// Sent as an image the model sees, after an `<image>` tag that names it
    /// (PromptFiles::ImageTag), or as the tag alone to a connection that opens it itself: PNG, JPEG or GIF.
    Image,
    /// Sent as text after the prompt, in a `<file>` block (PromptFiles::Blocks).
    Text,
    /// A folder of the project, named after the prompt by a `<folder>` tag (PromptFiles::Blocks).
    /// Nothing in it is read or sent: a connection that reads the project's files can look in it.
    Folder,
};

/// A file or a folder picked for a prompt. A file is read when it is added, and the prompt sends those bytes;
/// a later edit, move or removal of the file does not change what is sent. A connection that opens a project
/// image itself (ProviderCapabilities::OpensProjectImages) gets the turn only while the file holds those bytes.
struct PromptFile
{
    /// The path the `<file>` block, the `<image>` tag or the `<folder>` tag names, as UTF-8:
    /// relative to the project for a file in the project, else the file name alone; a folder is
    /// always in the project. Empty for an image pasted from the clipboard, which has no file
    /// (PromptFiles::FromClipboard). The path on disk never reaches a provider.
    std::string BlockPath;
    /// BlockPath is the path in the project, so a program that runs in the project's folder opens
    /// the file by it. False for a file outside the project and for one with no file on disk.
    bool InProject = false;
    /// The file name as UTF-8, as the strip, the conversation and the `<file>` block show it.
    std::string Name;
    PromptFileKind Kind = PromptFileKind::Text;
    /// The image's media type ("image/png"); empty for text and folders.
    std::string MediaType;
    /// The file's bytes: the image file, or the text as valid UTF-8; empty for a folder.
    std::string Bytes;
    /// The image's extent in pixels; 0 for text and folders.
    uint32_t Width = 0;
    uint32_t Height = 0;
};

} // namespace GameEngine
