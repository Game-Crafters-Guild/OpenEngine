#include "PlayerFileOpenList.h"

#include "FileSystem/FileOpenRecorder.h"
#include "Logger/Logger.h"
#include "Types/FlatMap.h"
#include "Types/PathUtils.h"

#include <format>
#include <utility>

namespace GameEngine
{

namespace
{
struct FileCounts
{
    uint64 Opens = 0;
    uint64 BytesRead = 0;
};

// `path` relative to `root` when it is under it, else the normal absolute path. Both as UTF-8 in generic form.
std::string ListedPath(const std::filesystem::path& path, const std::filesystem::path& root)
{
    const std::filesystem::path normal = path.lexically_normal();
    const std::filesystem::path relative = normal.lexically_relative(root);
    if (relative.empty() || *relative.begin() == "..")
        return PathToUtf8(normal);
    return PathToUtf8(relative);
}

// `path` with a backslash, a tab, a line feed and a carriage return written as \\, \t, \n and \r, so one file is one line.
std::string EscapedPath(const std::string& path)
{
    std::string escaped;
    escaped.reserve(path.size());
    for (const char c : path)
    {
        switch (c)
        {
        case '\\': escaped += "\\\\"; break;
        case '\t': escaped += "\\t"; break;
        case '\n': escaped += "\\n"; break;
        case '\r': escaped += "\\r"; break;
        default: escaped += c; break;
        }
    }
    return escaped;
}

// The root without a trailing separator, so that lexically_relative sees one element per folder.
std::filesystem::path NormalRoot(const std::filesystem::path& contentRoot)
{
    std::filesystem::path root = contentRoot.lexically_normal();
    if (root.has_relative_path() && root.filename().empty())
        root = root.parent_path();
    return root;
}
} // namespace

std::optional<PlayerFileOpenList> PlayerFileOpenList::Start(std::filesystem::path path,
                                                            std::filesystem::path contentRoot)
{
    std::ofstream file;
    if (!path.empty())
    {
        file.open(path, std::ios::binary | std::ios::trunc);
        if (!file.is_open())
        {
            Logger::Log::Error(
                "Player: could not create --file-open-list '{}'. Check that its folder exists and is writable.",
                PathToUtf8(path));
            return std::nullopt;
        }
    }
    return PlayerFileOpenList(std::move(path), std::move(contentRoot), std::move(file));
}

PlayerFileOpenList::PlayerFileOpenList(std::filesystem::path path, std::filesystem::path contentRoot,
                                       std::ofstream file)
    : m_Path(std::move(path))
    , m_ContentRoot(NormalRoot(contentRoot))
    , m_File(std::move(file))
    , m_Recording(!m_Path.empty())
{
    if (m_Recording)
        FileOpenRecorder::Start();
}

PlayerFileOpenList::PlayerFileOpenList(PlayerFileOpenList&& other)
    : m_Path(std::move(other.m_Path))
    , m_ContentRoot(std::move(other.m_ContentRoot))
    , m_File(std::move(other.m_File))
    , m_Recording(std::exchange(other.m_Recording, false))
{
}

PlayerFileOpenList::~PlayerFileOpenList()
{
    if (!m_Recording)
        return;
    const std::vector<RecordedFileOpen> files = FileOpenRecorder::Stop();
    m_File << Format(files, m_ContentRoot);
    // Close flushes the last bytes: check the stream after the close, so a failed last write is reported.
    m_File.close();
    if (m_File.fail())
    {
        Logger::Log::Error("Player: could not write --file-open-list '{}'. Check that its disk has free space.",
                           PathToUtf8(m_Path));
        return;
    }
    Logger::Log::Info("Player: wrote file-open list '{}': {} file(s) opened through the shared file reader",
                      PathToUtf8(m_Path), files.size());
}

std::string PlayerFileOpenList::Format(const std::vector<RecordedFileOpen>& files,
                                       const std::filesystem::path& contentRoot)
{
    const std::filesystem::path root = NormalRoot(contentRoot);
    FlatMap<std::string, FileCounts> counts;
    for (const RecordedFileOpen& file : files)
    {
        FileCounts& listed = counts.GetOrInsert(EscapedPath(ListedPath(PathFromUtf8(file.Path), root)));
        listed.Opens += file.Opens;
        listed.BytesRead += file.BytesRead;
    }
    std::string text = std::format(
        "# file-open list: {} file(s) opened through the engine's shared file reader; a path under {} is relative "
        "to it, any other path is absolute\n",
        counts.Size(), EscapedPath(PathToUtf8(root)));
    text += "# opens\tbytes\tpath\n";
    for (const auto& [path, listed] : counts)
        text += std::format("{}\t{}\t{}\n", listed.Opens, listed.BytesRead, path);
    return text;
}

} // namespace GameEngine
