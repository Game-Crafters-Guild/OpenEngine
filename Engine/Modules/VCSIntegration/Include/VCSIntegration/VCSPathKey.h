#pragma once

#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace GameEngine::VCS
{

/// How a version control tool reads a path argument on its command line. PathArgument builds the argument.
enum class PathArgumentForm : uint8_t
{
    /// git add, rm, checkout, diff and log: a pathspec, where '*', '?', '[' and a ':' at the start are pattern
    /// syntax. ":(literal)" makes git read each letter as itself. The caller puts "--" before the first path.
    GitPathspec,
    /// A GitPathspec that also ignores case: ":(icase,literal)".
    GitPathspecIgnoringCase,
    /// git mv, check-ignore, lfs lock and lfs unlock: a plain path, as it is. check-ignore refuses pathspec magic.
    /// The caller puts "--" before the first path, so a path that begins with '-' is not an option.
    GitPath,
    /// svn: the caller puts "--" before the first path, so a path that begins with '-' is not an option. svn reads
    /// the text after the last '@' as a peg revision, so a path that holds '@' gets '@' at its end.
    Subversion,
    /// lore and dv: no "--" is known for their option parsers, so a path that begins with '-' gets "./" in front.
    NoEndOfOptions,
};

/// The command-line argument for `path`, a path relative to the repository root, in the form that `form` names.
/// The separators of `path` do not change.
inline std::string PathArgument(std::string_view path, PathArgumentForm form)
{
    switch (form)
    {
    case PathArgumentForm::GitPathspec:
        return ":(literal)" + std::string(path);
    case PathArgumentForm::GitPathspecIgnoringCase:
        return ":(icase,literal)" + std::string(path);
    case PathArgumentForm::Subversion:
        return path.find('@') != std::string_view::npos ? std::string(path) + '@' : std::string(path);
    case PathArgumentForm::NoEndOfOptions:
        return path.starts_with('-') ? "./" + std::string(path) : std::string(path);
    case PathArgumentForm::GitPath:
        break;
    }
    return std::string(path);
}

// Repo-relative path for status-cache keys, computed lexically.
//
// GetFileStatus implementations run on UI bind paths in batches (the Assets
// panel queues one lookup per newly visible cell), and
// std::filesystem::relative canonicalizes BOTH operands with per-component
// stat syscalls. The inputs here are absolute paths produced by directory
// scans under the repository root, so a lexical computation matches the
// syscall result for them; anything the lexical form cannot express
// (different root, empty result) falls back to the filesystem call to keep
// the old behavior for oddball inputs. Returns an empty path on failure —
// callers treat that as Unversioned.
inline std::filesystem::path RepoRelative(const std::filesystem::path& filePath,
                                          const std::filesystem::path& repoRoot)
{
    if (filePath.empty() || repoRoot.empty())
        return {};

    const std::filesystem::path lexical = filePath.lexically_relative(repoRoot);
    if (!lexical.empty() && *lexical.begin() != "..")
        return lexical.lexically_normal();

    std::error_code ec;
    std::filesystem::path rel = std::filesystem::relative(filePath, repoRoot, ec);
    if (ec)
        return {};
    return rel;
}

/// Why ResolveRepositoryPath gives no repository-relative form for a path.
enum class RepositoryPathRefusal : uint8_t
{
    /// The path names a file or a folder inside the repository.
    None,
    /// The path is on another drive, in a sibling folder, or a relative name that resolves outside the repository.
    Outside,
    /// The path is the repository root. A tool reads the root as every file of the repository.
    Root,
    /// The path is empty, or the system cannot resolve it. RepositoryPath::Error holds the system's reason.
    Unresolved,
};

/// A path relative to the root of a repository, or the reason that it has no such form.
struct RepositoryPath
{
    /// The path relative to the repository root, with native separators. Empty when Refusal is not None.
    std::filesystem::path Relative;
    RepositoryPathRefusal Refusal = RepositoryPathRefusal::None;
    /// The system's reason when Refusal is Unresolved. Empty for an empty path.
    std::error_code Error;
};

/// `filePath` relative to `repositoryRoot`, for a path argument of a version control tool. Each provider calls it
/// before a tool gets a path, and refuses the action when Refusal is not None. Both paths become canonical for each
/// part that exists (links, junctions, 8.3 names, letter case, ".."), so a link inside the repository that points
/// out of it gives Outside. A relative `filePath` resolves against the current folder. It makes file system calls:
/// a status-cache key uses RepoRelative.
inline RepositoryPath ResolveRepositoryPath(const std::filesystem::path& filePath,
                                            const std::filesystem::path& repositoryRoot)
{
    RepositoryPath resolved;
    if (filePath.empty())
    {
        resolved.Refusal = RepositoryPathRefusal::Unresolved;
        return resolved;
    }

    std::filesystem::path relative = std::filesystem::relative(filePath, repositoryRoot, resolved.Error);
    if (resolved.Error)
        resolved.Refusal = RepositoryPathRefusal::Unresolved;
    else if (relative.empty() || *relative.begin() == "..")
        resolved.Refusal = RepositoryPathRefusal::Outside;
    else if (relative == ".")
        resolved.Refusal = RepositoryPathRefusal::Root;
    else
        resolved.Relative = std::move(relative);
    return resolved;
}

/// The warning for an action that ResolveRepositoryPath refused: what the provider refused, why, and the fix.
/// `provider` is the name of the provider, such as "Git". `action` is the verb of the sentence, such as "revert".
inline std::string RefusedPathWarning(std::string_view provider, std::string_view action,
                                      const std::filesystem::path& filePath,
                                      const std::filesystem::path& repositoryRoot, const RepositoryPath& refused)
{
    std::string text(provider);
    text += ": cannot ";
    text += action;
    switch (refused.Refusal)
    {
    case RepositoryPathRefusal::Outside:
        text += " '" + PathToUtf8(filePath) + "': the path is outside the repository '" + PathToUtf8(repositoryRoot) +
                "'. Choose a file inside the repository.";
        break;
    case RepositoryPathRefusal::Root:
        text += " '" + PathToUtf8(filePath) +
                "': the path is the root of the repository, and the tool reads the root as every file. Choose a "
                "file inside the repository.";
        break;
    case RepositoryPathRefusal::Unresolved:
        if (filePath.empty())
            text += ": the path is empty. Choose a file inside the repository '" + PathToUtf8(repositoryRoot) + "'.";
        else
            text += " '" + PathToUtf8(filePath) + "': the system cannot resolve the path (" +
                    refused.Error.message() + "). Make sure that the path is correct and that its folders can be "
                    "read, then try again.";
        break;
    case RepositoryPathRefusal::None:
        text += " '" + PathToUtf8(filePath) + "'.";
        break;
    }
    return text;
}

/// `filePath` relative to `repositoryRoot` for a path argument of an action of a provider, with native separators.
/// False after one warning from RefusedPathWarning: a refused path never reaches the tool, which reads an empty path
/// or the root as every file. `provider` is the name of the provider, such as "Git"; `action` is a verb, such as
/// "revert".
inline bool TryGetPathForAction(std::string_view provider, std::string_view action,
                                const std::filesystem::path& filePath, const std::filesystem::path& repositoryRoot,
                                std::filesystem::path& outRelativePath)
{
    RepositoryPath resolved = ResolveRepositoryPath(filePath, repositoryRoot);
    if (resolved.Refusal != RepositoryPathRefusal::None)
    {
        Logger::Log::Warning("{}", RefusedPathWarning(provider, action, filePath, repositoryRoot, resolved));
        return false;
    }
    outRelativePath = std::move(resolved.Relative);
    return true;
}

} // namespace GameEngine::VCS
