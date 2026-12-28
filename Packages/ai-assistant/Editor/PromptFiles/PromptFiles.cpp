#include "PromptFiles/PromptFiles.h"

#include "Providers/IAgentProvider.h"

#include "FileSystem/SharedFileRead.h"
#include "Image/Decode.h"
#include "Image/Encode.h"
#include "Image/ImageHeader.h"
#include "Types/FormatNumber.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <array>
#include <string_view>
#include <system_error>
#include <utility>

namespace GameEngine
{
namespace
{
// The leading bytes read to tell a file's kind: an image's signature, and a NUL in them marks
// a binary file, as version control tools judge it.
constexpr std::size_t kLeadingBytes = 8 * 1024;
// A project image is compared with its file in pieces of this size, so the check holds no second copy.
constexpr std::size_t kCompareChunkBytes = 64 * 1024;
// A pasted bitmap is decoded to 8-bit RGBA before it is written as PNG.
constexpr uint64_t kDecodedBytesPerPixel = 4;

std::span<const uint8_t> AsBytes(std::string_view text)
{
    return {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
}

// The media type the providers take for an image file that starts with `leading`; empty when
// it is not a PNG, a JPEG or a GIF.
std::string_view ImageMediaType(std::span<const uint8_t> leading)
{
    switch (Image::ReadImageFileFormat(leading))
    {
    case Image::ImageFileFormat::Png: return "image/png";
    case Image::ImageFileFormat::Jpeg: return "image/jpeg";
    case Image::ImageFileFormat::Gif: return "image/gif";
    case Image::ImageFileFormat::Webp:
    case Image::ImageFileFormat::Dds:
    case Image::ImageFileFormat::Other: return {};
    }
    return {};
}

bool IsText(std::string_view bytes)
{
    return bytes.find('\0') == std::string_view::npos && IsValidUtf8(bytes);
}

PromptFileLoad Refuse(std::string refusal)
{
    return {std::nullopt, std::move(refusal)};
}

// The refusals of Load: each names the file and the fix.
PromptFileLoad RefuseUnreadable(const std::string& name)
{
    return Refuse(name + " could not be read. Check that the file exists and that you can open it, then add it "
                         "again.");
}

PromptFileLoad RefuseFolderOutsideProject(const std::string& name)
{
    return Refuse(name + " is a folder outside the project, so the assistant cannot look in it. Add the files in "
                         "it instead.");
}

PromptFileLoad RefuseEmpty(const std::string& name)
{
    return Refuse(name + " is empty. Add a file that holds text or an image.");
}

PromptFileLoad RefuseChanged(const std::string& name)
{
    return Refuse(name + " changed while it was read. Wait until it is saved, then add it again.");
}

PromptFileLoad RefuseKind(const std::string& name)
{
    return Refuse(name + " is not a text file or a PNG, JPEG or GIF image, so it cannot be sent. Save it as one "
                         "of those, then add it again.");
}

PromptFileLoad RefuseTooLarge(const std::string& name, bool image)
{
    if (image)
        return Refuse(name + " is larger than " + FormatByteSize(PromptFiles::kMaxHeldImageBytes) +
                      ", the most image bytes the editor holds for one prompt. Save a smaller copy, then add it.");
    return Refuse(name + " is larger than " + FormatByteSize(PromptFiles::kMaxTextFileBytes) +
                  ", the most a text file can be. Add the part you need as a smaller file.");
}

PromptFileLoad RefuseHeader(const std::string& name)
{
    return Refuse(name + " could not be read as an image. Save it again as PNG or JPEG, then add it.");
}

// The end of an image's refusal: a smaller copy always helps, and a project image goes over
// Claude (Subscription) without the API's limits.
std::string ImageLimitFix(const PromptFile& image, const ProviderCapabilities& connection)
{
    if (connection.OpensProjectImages)
        return " Save a smaller copy, or save it in the project, where Claude (Subscription) opens it itself, then "
               "add it again.";
    if (image.InProject)
        return " Save a smaller copy and add it instead, or choose Claude (Subscription), which opens an image in "
               "the project itself.";
    return " Save a smaller copy, then add it instead.";
}

// The size of an image and the limit it passes, as the refusal shows them: in the provider's
// decimal units, or in bytes when the two round to the same figure.
std::pair<std::string, std::string> ShownSizeAndLimit(std::size_t size, std::size_t limit)
{
    std::pair<std::string, std::string> shown = {FormatDecimalByteSize(size), FormatDecimalByteSize(limit)};
    if (shown.first == shown.second)
        shown = {FormatGroupedWholeNumber(static_cast<double>(size)) + " bytes",
                 FormatGroupedWholeNumber(static_cast<double>(limit)) + " bytes"};
    return shown;
}

// The refusals of FromClipboard. The pasted image has no file, so the fix names the copy and the paste.
PromptFileLoad RefuseClipboardUnreadable()
{
    return Refuse("The image on the clipboard could not be read. Save it as a PNG or JPEG file, then add it with +.");
}

PromptFileLoad RefusePastedTooLarge(const std::string& name, uint32_t width, uint32_t height)
{
    return Refuse(name + " is " + std::to_string(width) + " x " + std::to_string(height) +
                  " pixels: decoded, it is larger than " + FormatByteSize(PromptFiles::kMaxHeldImageBytes) +
                  ", the most image bytes the editor holds for one prompt. Copy a smaller part of the image, then "
                  "paste it again.");
}

// The PNG file of the image that `file` holds; empty when the Image module does not decode it.
std::string EncodedAsPng(std::span<const uint8_t> file, std::string_view name)
{
    const Image::Image8 pixels = Image::Decode8(file, name, Image::DecodeChannels::Rgba);
    if (!pixels.Valid)
        return {};
    const std::vector<uint8_t> png = Image::EncodePng(pixels.Pixels, pixels.Width, pixels.Height);
    return std::string(png.begin(), png.end());
}

// The image a file's bytes hold, or its refusal.
PromptFileLoad ReadImage(PromptFile file, std::string_view mediaType)
{
    const Image::ImageHeader header = Image::ReadImageHeader(AsBytes(file.Bytes));
    if (!header.Valid)
        return RefuseHeader(file.Name);
    file.Kind = PromptFileKind::Image;
    file.MediaType = std::string(mediaType);
    file.Width = header.Width;
    file.Height = header.Height;
    return {std::move(file), {}};
}

// `path` without the separator it ends in, if any; a root such as "C:/" stays as it is.
std::filesystem::path WithoutTrailingSeparator(const std::filesystem::path& path)
{
    return path.has_filename() || !path.has_relative_path() ? path : path.parent_path();
}

// `path` relative to `projectRoot` when it lies inside it, else empty. A spelling of the root in another
// letter case is found by the file system, ancestor by ancestor up to the volume root; no link below the
// root is resolved.
std::filesystem::path ProjectRelativePath(const std::filesystem::path& path, const std::filesystem::path& projectRoot)
{
    if (std::filesystem::path relative = RelativePathUnderRoot(path, projectRoot); !relative.empty())
        return relative;
    std::error_code error;
    if (projectRoot.empty() || !std::filesystem::exists(projectRoot, error))
        return {};
    const std::filesystem::path normal = path.lexically_normal();
    for (std::filesystem::path ancestor = normal.parent_path(); !ancestor.empty(); ancestor = ancestor.parent_path())
    {
        if (std::filesystem::equivalent(ancestor, projectRoot, error))
            return normal.lexically_relative(ancestor);
        if (ancestor == ancestor.parent_path())
            break;
    }
    return {};
}

// Sets the path the `<file>` block of the file at `path` names: relative to `projectRoot` for a
// file in the project, else `file.Name` alone.
void SetBlockPath(PromptFile& file, const std::filesystem::path& path, const std::filesystem::path& projectRoot)
{
    const std::filesystem::path relative = ProjectRelativePath(path, projectRoot);
    file.InProject = !relative.empty();
    file.BlockPath = file.InProject ? PathToUtf8(relative) : file.Name;
}

// The folder at `path` as a reference: its name and its path in the project, nothing it holds.
// The project's own folder is named by ".".
PromptFileLoad ReadFolder(const std::filesystem::path& path, const std::filesystem::path& projectRoot,
                          const std::string& name)
{
    std::filesystem::path relative = ProjectRelativePath(path, projectRoot);
    std::error_code error;
    if (relative.empty() && !projectRoot.empty() && std::filesystem::equivalent(path, projectRoot, error))
        relative = ".";
    if (relative.empty())
        return RefuseFolderOutsideProject(name);
    PromptFile folder;
    folder.Name = name;
    folder.BlockPath = PathToUtf8(relative);
    folder.InProject = true;
    folder.Kind = PromptFileKind::Folder;
    return {std::move(folder), {}};
}

// ` name="…" path="…"` for `file`, escaped as XML: the attributes of every element a prompt names a file by.
std::string NameAndPathAttributes(const PromptFile& file)
{
    return " name=\"" + EscapeXml(file.Name, XmlEscapeMode::Attribute) + "\" path=\"" +
           EscapeXml(file.BlockPath, XmlEscapeMode::Attribute) + "\"";
}

// `<element name="…" path="…" />` for `file`.
std::string Tag(std::string_view element, const PromptFile& file)
{
    return "<" + std::string(element) + NameAndPathAttributes(file) + " />";
}
} // namespace

std::optional<std::string> PromptFiles::NameOf(const std::filesystem::path& requested)
{
    const std::filesystem::path path = WithoutTrailingSeparator(requested);
    // The whole path is checked too: the `<file>` block names its part under the project. On Windows a path
    // that is not valid UTF-16 has no exact UTF-8 form; elsewhere the bytes of the path must be valid UTF-8.
    if (!HasExactUtf8Form(path))
        return std::nullopt;
    std::string name = PathToUtf8(path.filename());
    if (name.empty() || !IsValidUtf8(PathToUtf8(path)))
        return std::nullopt;
    return name;
}

std::string PromptFiles::NameRefusal()
{
    return "A file was not added: its path is not valid text. Rename the file or the folder that holds it, then add it again.";
}

PromptFileLoad PromptFiles::Load(const std::filesystem::path& requested, const std::filesystem::path& projectRoot)
{
    const std::filesystem::path path = WithoutTrailingSeparator(requested);
    const std::optional<std::string> name = NameOf(path);
    if (!name)
        return Refuse(NameRefusal());
    std::error_code error;
    if (std::filesystem::is_directory(path, error))
        return ReadFolder(path, projectRoot, *name);
    if (!std::filesystem::is_regular_file(path, error))
        return RefuseUnreadable(*name);
    SharedFileReader reader;
    if (!reader.Open(path))
        return RefuseUnreadable(*name);
    const int64 size = reader.Size();
    if (size < 0)
        return RefuseUnreadable(*name);
    if (size == 0)
        return RefuseEmpty(*name);

    std::string leading(std::min<uint64_t>(static_cast<uint64_t>(size), kLeadingBytes), '\0');
    if (reader.Read(leading.data(), leading.size()) != static_cast<int64>(leading.size()))
        return RefuseChanged(*name);
    const std::string_view mediaType = ImageMediaType(AsBytes(leading));
    const bool image = !mediaType.empty();
    const uint64_t limit = image ? kMaxHeldImageBytes : kMaxTextFileBytes;
    if (static_cast<uint64_t>(size) > limit)
    {
        if (!image && leading.find('\0') != std::string::npos)
            return RefuseKind(*name);
        return RefuseTooLarge(*name, image);
    }

    PromptFile file;
    file.Name = *name;
    SetBlockPath(file, path, projectRoot);
    file.Bytes = std::move(leading);
    const std::size_t rest = static_cast<std::size_t>(size) - file.Bytes.size();
    file.Bytes.resize(static_cast<std::size_t>(size));
    if (rest > 0 && reader.Read(file.Bytes.data() + (file.Bytes.size() - rest), rest) != static_cast<int64>(rest))
        return RefuseChanged(*name);
    char extra = 0;
    if (reader.Read(&extra, 1) != 0)
        return RefuseChanged(*name);

    if (image)
        return ReadImage(std::move(file), mediaType);
    if (!IsText(file.Bytes))
        return RefuseKind(*name);
    file.Kind = PromptFileKind::Text;
    return {std::move(file), {}};
}

PromptFileLoad PromptFiles::FromClipboard(std::string name, std::span<const uint8_t> file)
{
    const Image::ImageHeader header = Image::ReadImageHeader(file);
    if (!header.Valid)
        return RefuseClipboardUnreadable();
    PromptFile image;
    image.Name = std::move(name);
    std::string_view mediaType = ImageMediaType(file);
    if (mediaType.empty())
    {
        // The extent is checked from the header first, so that no bitmap past the held bound is decoded.
        if (uint64_t{header.Width} * header.Height * kDecodedBytesPerPixel > kMaxHeldImageBytes)
            return RefusePastedTooLarge(image.Name, header.Width, header.Height);
        image.Bytes = EncodedAsPng(file, image.Name);
        if (image.Bytes.empty())
            return RefuseClipboardUnreadable();
        mediaType = "image/png";
    }
    else
    {
        image.Bytes.assign(reinterpret_cast<const char*>(file.data()), file.size());
    }
    return ReadImage(std::move(image), mediaType);
}

std::string PromptFiles::JoinRefusal(std::size_t presentBytes, const PromptFile& file)
{
    if (file.Kind == PromptFileKind::Folder)
        return {};
    const bool image = file.Kind == PromptFileKind::Image;
    const std::size_t limit = image ? kMaxHeldImageBytes : kMaxPromptTextBytes;
    if (presentBytes + file.Bytes.size() <= limit)
        return {};
    if (image)
        return file.Name + " was not added: with it, the prompt's images are larger than " + FormatByteSize(limit) +
               ", the most image bytes the editor holds for one prompt. Remove one, then add it again.";
    return file.Name + " was not added: with it, the prompt's text files are larger than " + FormatByteSize(limit) +
           ", the most a prompt holds. Remove one, then add it again.";
}

std::size_t PromptFiles::Count(std::span<const PromptFile> files, PromptFileKind kind)
{
    return static_cast<std::size_t>(
        std::count_if(files.begin(), files.end(), [kind](const PromptFile& file) { return file.Kind == kind; }));
}

bool PromptFiles::SentAsBytes(const PromptFile& image, const ProviderCapabilities& connection)
{
    return !(connection.OpensProjectImages && image.InProject);
}

std::string PromptFiles::ImageRefusal(const PromptFile& image, const ProviderCapabilities& connection)
{
    if (!connection.SendsImages)
        return "This provider cannot send images. Remove the images from the prompt, or choose a Claude provider.";
    if (!SentAsBytes(image, connection))
        return {};
    if (image.Bytes.size() > kMaxImageBytes)
    {
        const auto [size, limit] = ShownSizeAndLimit(image.Bytes.size(), kMaxImageBytes);
        return image.Name + " is " + size + "; the Claude API takes an image of at most " + limit + ", " +
               FormatDecimalByteSize(kMaxImageBase64Bytes) + " once encoded." + ImageLimitFix(image, connection);
    }
    if (image.Width > kMaxImageSide || image.Height > kMaxImageSide)
        return image.Name + " is " + std::to_string(image.Width) + " x " + std::to_string(image.Height) +
               " pixels; the Claude API takes an image of at most " + std::to_string(kMaxImageSide) +
               " pixels on each side." + ImageLimitFix(image, connection);
    return {};
}

std::string PromptFiles::SendRefusal(std::span<const PromptFile> files, const ProviderCapabilities& connection)
{
    for (const PromptFile& file : files)
        if (file.Kind == PromptFileKind::Image)
            if (std::string refusal = ImageRefusal(file, connection); !refusal.empty())
                return refusal;
    return {};
}

std::string PromptFiles::FoldersSendRefusal(std::size_t folders, bool readsProjectFiles)
{
    if (folders == 0 || readsProjectFiles)
        return {};
    const std::string remove = folders == 1 ? "Remove the folder" : "Remove the folders";
    return "This provider cannot read project files, so the assistant cannot open a folder. " + remove +
           " from the prompt, or choose Codex (Subscription).";
}

std::string PromptFiles::ProjectImageRefusal(const PromptFile& image, const std::filesystem::path& projectRoot)
{
    SharedFileReader reader;
    if (!reader.Open(projectRoot / PathFromUtf8(image.BlockPath)) || reader.Size() < 0)
        return image.Name + " could not be read from the project. Check that " + image.BlockPath +
               " exists and that you can open it, or remove it from the prompt, then send it again.";
    const std::string changed = image.Name + " changed after it was added. Remove it and add it again, so that the "
                                             "prompt sends what the file holds now.";
    if (static_cast<uint64_t>(reader.Size()) != image.Bytes.size())
        return changed;
    std::array<char, kCompareChunkBytes> chunk{};
    for (std::size_t offset = 0; offset < image.Bytes.size(); offset += chunk.size())
    {
        const std::size_t count = std::min(chunk.size(), image.Bytes.size() - offset);
        if (reader.Read(chunk.data(), count) != static_cast<int64>(count) ||
            std::string_view(chunk.data(), count) != std::string_view(image.Bytes).substr(offset, count))
            return changed;
    }
    return {};
}

std::string PromptFiles::Blocks(std::span<const PromptFile> files)
{
    std::string blocks;
    for (const PromptFile& file : files)
    {
        if (file.Kind == PromptFileKind::Image)
            continue;
        if (!blocks.empty())
            blocks += "\n\n";
        if (file.Kind == PromptFileKind::Folder)
        {
            blocks += Tag("folder", file);
            continue;
        }
        blocks += "<file" + NameAndPathAttributes(file) + ">\n" + EscapeXml(file.Bytes, XmlEscapeMode::Text);
        if (blocks.back() != '\n')
            blocks += '\n';
        blocks += "</file>";
    }
    return blocks;
}

std::string PromptFiles::ImageTag(const PromptFile& image)
{
    if (image.BlockPath.empty())
        return "<image name=\"" + EscapeXml(image.Name, XmlEscapeMode::Attribute) + "\" source=\"clipboard\" />";
    return Tag("image", image);
}

} // namespace GameEngine
