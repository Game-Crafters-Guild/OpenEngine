#include "Scripting/ContentFileABI.h"

#include "AbiTextOut.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetSourceAlias.h"
#include "Core/Engine.h"
#include "DllEngineBootstrap.h"
#include "FileSystem/Content/ContentSources.h"
#include "FileSystem/FileFacts.h"
#include "FileSystem/SharedFileRead.h"
#include "ScriptThunks.h"
#include "Types/ByteBuffer.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <cstddef>
#include <exception>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace
{
constexpr const char* kReadFunction = "GE_Content_ReadFile (GameContent.ReadFile)";
constexpr const char* kListFunction = "GE_Content_ListFolder (GameContent.ListFolder)";

GE_Result FailedFor(const std::filesystem::path& file, const char* what)
{
    return GameEngine::ScriptingAbi::CallFailed(kReadFunction,
                                                ("the file '" + GameEngine::PathToUtf8(file) + "' " + what).c_str());
}

GE_Result SizeOut(const std::filesystem::path& file, std::uint64_t size, int32_t* outLen)
{
    if (size > static_cast<std::uint64_t>(std::numeric_limits<int32_t>::max()))
        return FailedFor(file, "is 2 GiB or more");
    *outLen = static_cast<int32_t>(size);
    return GE_Result_Ok;
}

// The size of the file at `file`, with no read of its bytes: from the mounted content's index or folder, else from
// the disk. A file that neither has is NotFound.
GE_Result FileSizeOut(const std::filesystem::path& file, int32_t* outLen)
{
    GameEngine::ByteBuffer none;
    GameEngine::FileSystem::FileFacts facts;
    std::string error;
    using Read = GameEngine::FileSystem::ContentSources::Read;
    const Read mounted = GameEngine::FileSystem::MountedContent().ReadRange(file, 0, 0, none, facts, error);
    if (mounted == Read::Done)
        return SizeOut(file, static_cast<std::uint64_t>(facts.Size), outLen);
    if (mounted == Read::Failed)
        return GameEngine::ScriptingAbi::CallFailed(kReadFunction, error.c_str());
    GameEngine::SharedFileReader reader(file);
    const auto size = reader.IsOpen() ? reader.Size() : -1;
    if (size >= 0)
        return SizeOut(file, static_cast<std::uint64_t>(size), outLen);
    if (!GameEngine::FileSystem::ContentOrDiskHasFile(file))
        return GE_Result_NotFound;
    return FailedFor(file, "did not read");
}

// Copies the file at `file` out under the AbiTextOut contract. A file that neither the content nor the disk has is
// NotFound; a file that is there and does not read, or does not fit an int32_t size, fails with a last error.
GE_Result CopyFileOut(const std::filesystem::path& file, uint8_t* buffer, int32_t bufferLen, int32_t* outLen)
{
    GameEngine::ByteBuffer bytes;
    if (!GameEngine::ReadFileBytesShared(file, bytes))
    {
        if (!GameEngine::FileSystem::ContentOrDiskHasFile(file))
            return GE_Result_NotFound;
        return FailedFor(file, "did not read");
    }
    if (bytes.Size() > static_cast<std::size_t>(std::numeric_limits<int32_t>::max()))
        return FailedFor(file, "is 2 GiB or more");
    return GameEngine::ScriptingAbi::CopyTextOut(
        std::string_view(reinterpret_cast<const char*>(bytes.Data()), bytes.Size()), reinterpret_cast<char*>(buffer),
        bufferLen, outLen);
}

// The names in `folder`, each followed by a NUL: the files, then the folders, each of them with a '/' at its end.
std::string ListingText(const std::filesystem::path& folder)
{
    const GameEngine::FileSystem::FolderListing listing = GameEngine::FileSystem::ListContentOrDiskFolder(folder);
    std::string text;
    for (const std::filesystem::path& file : listing.Files)
    {
        text += GameEngine::PathToUtf8(file.filename());
        text.push_back('\0');
    }
    for (const std::filesystem::path& child : listing.Folders)
    {
        text += GameEngine::PathToUtf8(child.filename());
        text.push_back('/');
        text.push_back('\0');
    }
    return text;
}

// Where in `path` the colon is that ends a package alias, or npos: a colon after a '/' ends none.
std::size_t AliasColon(std::string_view path)
{
    const std::size_t first = path.find_first_of(":/");
    return first != std::string_view::npos && path[first] == ':' ? first : std::string_view::npos;
}

// `text` with each control character written as \xNN, so that a message shows it.
std::string Printable(std::string_view text)
{
    constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    for (const char c : text)
    {
        const auto byte = static_cast<unsigned char>(c);
        if (byte >= 0x20)
            out.push_back(c);
        else
            out += {'\\', 'x', kHex[byte >> 4], kHex[byte & 0xF]};
    }
    return out;
}

// Why one of the parts of `names`, separated by '/', is no name that Windows, macOS and Linux all take, or empty when
// each is one.
std::string NamesFault(std::string_view names)
{
    for (const std::string_view name : GameEngine::Split(names, '/'))
    {
        if (name.empty())
            return "has an empty name: a '/' at its start, or two '/' together";
        if (name.back() == '.' || name.back() == ' ')
            return "has the name '" + Printable(name) +
                   "', which ends in a dot or a space: no Windows file name does, so neither '.' nor '..' is taken";
        if (GameEngine::IsWindowsSpecialPathPart(name))
            return "has the name '" + Printable(name) +
                   "', which Windows opens as a device (CON, PRN, AUX, NUL, CONIN$, CONOUT$, COM0 to COM9, LPT0 to "
                   "LPT9, or COM or LPT with a superscript 1, 2 or 3, with any extension), not as a file";
        for (const char c : name)
        {
            if (static_cast<unsigned char>(c) >= 0x20 && std::string_view("<>:\"|?*\\").find(c) == std::string_view::npos)
                continue;
            return "has the name '" + Printable(name) + "' with the character '" + Printable(std::string_view(&c, 1)) +
                   "', which no Windows file name holds" + (c == '\\' ? ": separate folders with '/'" : "");
        }
        if (name.starts_with(".."))
            return "has the name '" + Printable(name) +
                   "', which starts with '..': macOS reads a name such as '..namedfork' as a part of a file, not as a "
                   "file";
    }
    return {};
}

// Why `path` is no path of the game's content, or empty when it is one. The root is the asset root, or a package's
// alias with no white space around it, a colon and one '/' or none; "." names the root. A folder's path may end in
// one '/', a file's (`aFile`) not. Each later part passes NamesFault, so no path leaves its root on any platform.
std::string ContentPathFault(std::string_view path, bool aFile)
{
    std::string_view names = path;
    if (const std::size_t colon = AliasColon(path); colon != std::string_view::npos)
    {
        const std::string_view alias = path.substr(0, colon);
        using namespace GameEngine::AssetPathSyntax;
        if (alias.empty())
            return "starts with a colon, with no package alias before it";
        // ResolveAssetPath reads one letter and a colon as a Windows drive, not as an alias.
        if (alias.size() == 1 && GameEngine::IsAsciiLetter(alias[0]))
            return "starts with a drive letter";
        if (!IsValidAssetSourceAlias(GameEngine::ToLowerAscii(alias)))
            return "starts with '" + Printable(alias) +
                   "', which is no package alias: an alias holds only ASCII letters, digits, '-' and '_'";
        names.remove_prefix(colon + 1);
        if (names.starts_with('/'))
        {
            names.remove_prefix(1);
            if (names == "." || names == "./")
                return "names the package's root as '/.': write the root as '" + std::string(alias) + ":.'";
        }
        if (names.empty())
            return "names the package alias '" + std::string(alias) + "' and nothing after it";
    }
    const bool endsInSlash = names.size() > 1 && names.ends_with('/');
    if (endsInSlash)
        names.remove_suffix(1);
    if (names != ".")
    {
        if (std::string fault = NamesFault(names); !fault.empty())
            return fault;
    }
    if (aFile && endsInSlash)
        return "ends in '/', which names a folder: ReadFile reads a file, so write its path with no '/' at the end";
    return {};
}

// Refuses a call whose arguments the export cannot take, with a last error that says which; Ok when it takes them.
GE_Result CheckArguments(const char* function, const char* pathUtf8, int32_t pathLength, const void* buffer,
                         int32_t bufferLen, const int32_t* outLen)
{
    using namespace GameEngine::ScriptingAbi;
    if (!outLen)
        return RefuseNull(function, "outLen");
    if (!pathUtf8)
        return RefuseNull(function, "pathUtf8");
    if (pathLength <= 0)
        return RefuseArgument(std::string(function) + ": `pathLength` is " + std::to_string(pathLength) +
                              ". Pass the path's byte count, 1 or more");
    if (bufferLen < 0)
        return RefuseNegativeLength(function, "bufferLen");
    if (!buffer && bufferLen != 0)
        return RefuseArgument(std::string(function) + ": `buffer` is a null pointer and `bufferLen` is " +
                              std::to_string(bufferLen) + ". Pass a buffer, or a bufferLen of 0 to ask the size");
    const std::string_view path(pathUtf8, static_cast<std::size_t>(pathLength));
    const std::string fault = ContentPathFault(path, function == kReadFunction);
    if (fault.empty())
        return GE_Result_Ok;
    return RefuseArgument(std::string(function) + ": the path '" + Printable(path) + "' " + fault +
                          ". The content calls read the game's own files: pass a path under the asset root, such as "
                          "Data/levels.json, or a package's alias and a path under its root, such as "
                          "mypackage:Data/levels.json. Read other files with System.IO, and saves with PlatformServices");
}

// The file or folder that `path` names, or a refusal that names the package alias when the game has no package of it.
// Any thread: ResolveAssetPath reads the package list under its lock and returns a copy, so a package that the Editor
// takes away after the resolve leaves a path that the read finds or does not, as any missing file.
GE_Result ResolveContentPath(const char* function, const GameEngine::AssetManager& assetManager, std::string_view path,
                             std::filesystem::path& outResolved)
{
    outResolved = assetManager.ResolveAssetPath(GameEngine::PathFromUtf8(path));
    if (!outResolved.empty())
        return GE_Result_Ok;
    const std::string_view alias = GameEngine::Split(path, ':').front();
    return GameEngine::ScriptingAbi::RefuseArgument(
        std::string(function) + ": the path '" + std::string(path) + "' names the package alias '" +
        std::string(alias) + "', which no package of the game has. Use the alias of one of the game's packages");
}

// The asset manager of the running engine, or null when no engine runs.
GameEngine::AssetManager* RunningAssetManager()
{
    if (GameEngine::DllBootstrap::EnsureEngineInitialized() != GE_Result_Ok)
        return nullptr;
    return GameEngine::EngineCore::GetInstance().TryGetAssetManager();
}
} // namespace

GE_API GE_Result GE_CDECL GE_Content_ReadFile(const char* pathUtf8, int32_t pathLength, uint8_t* buffer,
                                              int32_t bufferLen, int32_t* outLen)
{
    try
    {
        if (outLen)
            *outLen = 0;
        if (const GE_Result checked = CheckArguments(kReadFunction, pathUtf8, pathLength, buffer, bufferLen, outLen);
            checked != GE_Result_Ok)
            return checked;
        GameEngine::AssetManager* assetManager = RunningAssetManager();
        if (!assetManager)
            return GE_Result_NotInitialized;
        const std::string_view path(pathUtf8, static_cast<std::size_t>(pathLength));
        std::filesystem::path file;
        if (const GE_Result resolved = ResolveContentPath(kReadFunction, *assetManager, path, file);
            resolved != GE_Result_Ok)
            return resolved;
        if (!buffer)
            return FileSizeOut(file, outLen);
        return CopyFileOut(file, buffer, bufferLen, outLen);
    }
    catch (const std::exception& exception)
    {
        return GameEngine::ScriptingAbi::CallFailed(kReadFunction, exception.what());
    }
    catch (...)
    {
        return GameEngine::ScriptingAbi::CallFailed(kReadFunction, "an unknown exception");
    }
}

GE_API GE_Result GE_CDECL GE_Content_ListFolder(const char* pathUtf8, int32_t pathLength, char* buffer,
                                                int32_t bufferLen, int32_t* outLen)
{
    try
    {
        if (outLen)
            *outLen = 0;
        if (const GE_Result checked = CheckArguments(kListFunction, pathUtf8, pathLength, buffer, bufferLen, outLen);
            checked != GE_Result_Ok)
            return checked;
        GameEngine::AssetManager* assetManager = RunningAssetManager();
        if (!assetManager)
            return GE_Result_NotInitialized;
        const std::string_view path(pathUtf8, static_cast<std::size_t>(pathLength));
        std::filesystem::path folder;
        if (const GE_Result resolved = ResolveContentPath(kListFunction, *assetManager, path, folder);
            resolved != GE_Result_Ok)
            return resolved;
        const std::string text = ListingText(folder);
        if (text.size() > static_cast<std::size_t>(std::numeric_limits<int32_t>::max()))
            return GameEngine::ScriptingAbi::CallFailed(kListFunction, "the listing is 2 GiB or more");
        return GameEngine::ScriptingAbi::CopyTextOut(text, buffer, bufferLen, outLen);
    }
    catch (const std::exception& exception)
    {
        return GameEngine::ScriptingAbi::CallFailed(kListFunction, exception.what());
    }
    catch (...)
    {
        return GameEngine::ScriptingAbi::CallFailed(kListFunction, "an unknown exception");
    }
}
