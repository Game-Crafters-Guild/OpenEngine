#include "Engine/Build/PlayerSourcePreparation.h"

#include "Types/PathUtils.h"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <unordered_set>

namespace GameEngine
{

namespace fs = std::filesystem;

bool CollectCustomPlayerSources(const fs::path& assetRoot, std::vector<fs::path>& sources, std::string& error)
{
    sources.clear();
    error.clear();
    std::error_code ec;
    const fs::path sourceDir = assetRoot / "Source";
    // A missing Source path, or one that is not a folder, holds no sources. Any other failed query is an error,
    // because the folder can hold the project's own entry point.
    const fs::file_status sourceStatus = fs::status(sourceDir, ec);
    if (sourceStatus.type() == fs::file_type::not_found || (!ec && !fs::is_directory(sourceStatus)))
        return true;
    // A failed increment ends the iterator and names no path, so `current` keeps the last entry.
    // When the iterator cannot open a folder, that entry is the folder.
    fs::path current = sourceDir;
    fs::recursive_directory_iterator it;
    if (!ec)
        it = fs::recursive_directory_iterator(sourceDir, ec);
    for (const fs::recursive_directory_iterator end; !ec && it != end; it.increment(ec))
    {
        current = it->path();
        // A link to a missing file has the type not_found: it is not a regular file and no error, as for the query
        // without an error code.
        const fs::file_status status = it->status(ec);
        if (ec && status.type() == fs::file_type::not_found)
            ec.clear();
        if (ec)
            break;
        const auto extension = current.extension();
        if (fs::is_regular_file(status) && (extension == ".cpp" || extension == ".h"))
            sources.push_back(current);
    }
    if (ec)
    {
        sources.clear();
        error = "The Source folder cannot be read: " + PathToUtf8(current) + " (" + ec.message() +
                "). Check that the folder can be read, or remove the entry, then build again.";
        return false;
    }
    std::sort(sources.begin(), sources.end());
    return true;
}

bool PreparePlayerSources(const fs::path& templateDir,
                          const fs::path& generatedSourceDir,
                          const std::vector<fs::path>& customSources,
                          std::vector<fs::path>& sources,
                          std::string& error)
{
    sources.clear();
    error.clear();
    try
    {
        std::unordered_set<std::string> paths;
        bool customApplication = false;
        for (const auto& source : customSources)
        {
            if (paths.insert(PathToUtf8(fs::weakly_canonical(source))).second)
                sources.push_back(source);
            const auto filename = source.filename();
            customApplication |= filename == "main.cpp" || filename == "PlayerApplication.cpp";
        }
        if (customApplication)
            return true;

        const auto manifestPath = templateDir / "DesktopSources.txt";
        std::ifstream manifest(manifestPath);
        if (!manifest)
        {
            error = "Desktop Player source manifest not found: " + PathToUtf8(manifestPath) +
                    ". Rebuild or install a matching Editor SDK.";
            return false;
        }

        // Validate the complete list before writing anything. It is shared with
        // Apps/Player's desktop CMake target; Web sources are a separate target.
        std::vector<fs::path> templates;
        std::unordered_set<std::string> templatePaths;
        std::string line;
        while (std::getline(manifest, line))
        {
            const auto first = line.find_first_not_of(" \t\r");
            if (first == std::string::npos || line[first] == '#')
                continue;
            line = line.substr(first, line.find_last_not_of(" \t\r") - first + 1);
            const fs::path relative(line);
            const bool unsafe = relative.has_root_path() || line.find('\\') != std::string::npos ||
                line.find(':') != std::string::npos || line.find(';') != std::string::npos ||
                std::any_of(relative.begin(), relative.end(), [](const fs::path& part) {
                    return part == ".." || part == ".";
                });
            if (unsafe || (relative.extension() != ".cpp" && relative.extension() != ".h"))
            {
                error = "Invalid desktop Player source '" + line + "' in " + PathToUtf8(manifestPath);
                return false;
            }
            if (!fs::is_regular_file(templateDir / relative))
            {
                error = "Desktop Player template source not found: " + PathToUtf8(templateDir / relative);
                return false;
            }
            if (templatePaths.insert(PathToUtf8(relative)).second)
                templates.push_back(relative);
        }
        if (manifest.bad() || templates.empty())
        {
            error = "Could not read a nonempty desktop Player source list: " + PathToUtf8(manifestPath);
            return false;
        }

        auto readBytes = [](const fs::path& path, std::string& bytes) {
            std::ifstream in(path, std::ios::binary);
            if (!in)
                return false;
            bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            return !in.bad();
        };
        for (const auto& relative : templates)
        {
            const auto source = templateDir / relative;
            const auto destination = generatedSourceDir / relative;
            std::string sourceBytes, destinationBytes;
            if (!readBytes(source, sourceBytes))
            {
                error = "Failed to read desktop Player template: " + PathToUtf8(source);
                return false;
            }
            if (!readBytes(destination, destinationBytes) || sourceBytes != destinationBytes)
            {
                fs::create_directories(destination.parent_path());
                fs::copy_file(source, destination, fs::copy_options::overwrite_existing);
            }
            if (paths.insert(PathToUtf8(fs::weakly_canonical(destination))).second)
                sources.push_back(destination);
        }
        return true;
    }
    catch (const fs::filesystem_error& e)
    {
        error = "Failed to prepare desktop Player sources: " + PathToUtf8(e.path1()) + " (" + e.code().message() +
                "). Check that this path can be read and written and that its disk has free space, then build again.";
        return false;
    }
}

} // namespace GameEngine
