// ContentArchiveTool: writes and reads the content archive (.gepak) for the web scripts (Tools/Web), through the
// engine's one writer and one reader.
//
//   ContentArchiveTool pack <folder> <archive> [<path list>]   every file under <folder>, or the relative paths
//                                                               the list names, one a line
//   ContentArchiveTool list <archive>                          one path a line
//   ContentArchiveTool check <archive>                         opens the archive and reads every file
//   ContentArchiveTool unpack <archive> <folder>               writes every file under <folder>
//
// Exit code 0 on success, 1 when the archive or a file is refused (the message on stderr states the fix), 2 for a
// wrong command line.

#include "FileSystem/Content/ContentArchive.h"
#include "FileSystem/Content/ContentArchiveWriter.h"
#include "FileSystem/FileSystem.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace
{

using GameEngine::PathFromUtf8;
using GameEngine::PathToUtf8;
using GameEngine::FileSystem::AddStorage;
using GameEngine::FileSystem::ContentArchive;
using GameEngine::FileSystem::ContentArchiveWriter;

constexpr int kRefused = 1;
constexpr int kUsage = 2;
// The word ahead of pack's folder that asks for every file to be stored as is.
constexpr std::string_view kStoredOption = "--stored";

int Usage()
{
    std::fputs("usage: ContentArchiveTool pack [--stored] <folder> <archive> [<path list>]\n"
               "       ContentArchiveTool list <archive>\n"
               "       ContentArchiveTool check <archive>\n"
               "       ContentArchiveTool unpack <archive> <folder>\n"
               "--stored stores every packed file as is.\n",
               stderr);
    return kUsage;
}

int Refused(const std::string& error)
{
    std::fprintf(stderr, "ContentArchiveTool: %s\n", error.c_str());
    return kRefused;
}

// The paths of every regular file under `folder` except `output`, relative to it with '/' separators, sorted. An
// archive written into the folder it packs would otherwise hold the archive of the run before.
std::vector<std::string> FilesUnder(const std::filesystem::path& folder, const std::filesystem::path& output)
{
    // The walk gives each file under the extended-length root, so a file name is taken relative to that root.
    const std::filesystem::path walkRoot = GameEngine::FileSystem::ExtendedLengthPath(folder);
    std::filesystem::path extendedOutput;
    const std::filesystem::path& systemOutput = GameEngine::FileSystem::SystemPathOf(output, extendedOutput);
    std::vector<std::string> paths;
    for (const std::filesystem::path& file : GameEngine::FileSystem::ListFilesUnder(walkRoot))
    {
        std::error_code compareError;
        if (!std::filesystem::equivalent(file, systemOutput, compareError))
            paths.push_back(PathToUtf8(file.lexically_relative(walkRoot)));
    }
    std::ranges::sort(paths);
    return paths;
}

// The non-empty lines of the file `list`, or none when it cannot be read.
std::optional<std::vector<std::string>> ListedPaths(const std::filesystem::path& list)
{
    std::filesystem::path extendedList;
    std::ifstream in(GameEngine::FileSystem::SystemPathOf(list, extendedList), std::ios::binary);
    if (!in)
        return std::nullopt;
    const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    std::vector<std::string> paths;
    for (std::string_view line : GameEngine::Split(text, '\n'))
    {
        if (line.ends_with('\r'))
            line.remove_suffix(1);
        if (!line.empty())
            paths.emplace_back(line);
    }
    return paths;
}

int Pack(const std::filesystem::path& folder,
         const std::filesystem::path& file,
         const std::filesystem::path* list,
         AddStorage storage)
{
    std::vector<std::string> paths;
    if (list == nullptr)
        paths = FilesUnder(folder, file);
    else if (std::optional<std::vector<std::string>> listed = ListedPaths(*list))
        paths = std::move(*listed);
    else
        return Refused("cannot read the path list '" + PathToUtf8(*list) + "'; write one relative path a line");
    ContentArchiveWriter writer;
    std::string error;
    if (!writer.AddFilesUnder(folder, paths, error, storage) || !writer.Write(file, error))
        return Refused(error);
    std::printf("%s: %zu files\n", PathToUtf8(file).c_str(), paths.size());
    return 0;
}

int List(const ContentArchive& archive)
{
    for (const std::string& path : archive.Paths())
        std::printf("%s\n", path.c_str());
    return 0;
}

int Check(const ContentArchive& archive, const std::filesystem::path& file)
{
    std::uint64_t total = 0;
    std::string error;
    const auto count = [&total](std::span<const std::uint8_t> block, std::string&)
    {
        total += block.size();
        return true;
    };
    // Each file is read in blocks, so a file of any size is checked.
    const std::vector<std::string> paths = archive.Paths();
    for (const std::string& path : paths)
    {
        if (!archive.ReadInBlocks(archive.IndexOf(path).value(), count, error))
            return Refused(error);
    }
    std::printf("%s: %zu files, %llu bytes, every file reads\n", PathToUtf8(file).c_str(), paths.size(),
                static_cast<unsigned long long>(total));
    return 0;
}

// The command line as UTF-8 text, the command first; paths go through PathFromUtf8.
int Run(const std::vector<std::string>& args)
{
    if (args.size() < 2)
        return Usage();
    const std::string_view command = args[0];
    // pack's option word comes ahead of its folder, so the words after the option are those of a plain pack.
    const bool stored = command == "pack" && args[1] == kStoredOption;
    const std::size_t folderAt = stored ? 2 : 1;
    if (command == "pack" && (args.size() == folderAt + 2 || args.size() == folderAt + 3))
    {
        const bool listed = args.size() == folderAt + 3;
        const std::filesystem::path list = listed ? PathFromUtf8(args[folderAt + 2]) : std::filesystem::path{};
        return Pack(PathFromUtf8(args[folderAt]), PathFromUtf8(args[folderAt + 1]), listed ? &list : nullptr,
                    stored ? AddStorage::AsIs : AddStorage::WriterDecides);
    }
    const bool readsOne = (command == "list" || command == "check") && args.size() == 2;
    if (!readsOne && !(command == "unpack" && args.size() == 3))
        return Usage();

    const std::filesystem::path file = PathFromUtf8(args[1]);
    std::string error;
    const std::optional<ContentArchive> archive = ContentArchive::Open(file, error);
    if (!archive)
        return Refused(error);
    if (command == "list")
        return List(*archive);
    if (command == "check")
        return Check(*archive, file);
    if (!archive->UnpackTo(PathFromUtf8(args[2]), error))
        return Refused(error);
    std::printf("%s: %zu files unpacked\n", PathToUtf8(file).c_str(), archive->Paths().size());
    return 0;
}

} // namespace

// Run takes the arguments as UTF-8. The narrow arguments of a main are UTF-8 only from Windows 10 version 1903 on
// (cmake/Utf8CodePage.cmake), so the wide arguments are converted instead. An argument that is not valid UTF-16 has no
// exact UTF-8 form and would name another file, so it is refused.
#if defined(_WIN32)
int wmain(int argc, wchar_t** argv)
{
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i)
    {
        const std::filesystem::path argument(argv[i]);
        if (!GameEngine::HasExactUtf8Form(argument))
        {
            std::fprintf(stderr, "ContentArchiveTool: argument %d is not valid UTF-16 text, so the tool would act on "
                                 "another name; rename the file or folder to valid Unicode\n", i);
            return kUsage;
        }
        args.push_back(PathToUtf8(argument));
    }
    return Run(args);
}
#else
int main(int argc, char** argv)
{
    return Run(std::vector<std::string>(argv + 1, argv + argc));
}
#endif
