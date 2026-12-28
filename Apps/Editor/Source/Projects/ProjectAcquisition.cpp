#include "Projects/ProjectAcquisition.h"

#include "Editor/EditorPaths.h"
#include "Editor/Settings/SettingsStore.h"
#include "Editor/ZipArchiveReader.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "Projects/ProjectStartupScene.h"
#include "Engine/Build/CancellableShellProcess.h"
#include "Engine/Build/GameConfig.h"
#include "Platform/Capabilities.h"
#include "Platform/HttpClient.h"
#include "Platform/Process.h"
#include "Core/Application.h"
#include "JobSystem/JobChannel.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <optional>
#include <span>
#include <system_error>
#include <vector>

namespace GameEngine::Editor
{

namespace fs = std::filesystem;

namespace
{

// Downloaded project archives are buffered in memory before extraction.
constexpr size_t kMaxProjectArchiveBytes = 512ull * 1024 * 1024;

// The most a project archive writes when it is extracted, in gibibytes. A downloaded archive is
// at most kMaxProjectArchiveBytes, and a project's files (textures and meshes, mostly compressed
// already) unpack to a few times that; a hostile archive stops here instead of filling the disk.
constexpr std::uint64_t kMaxProjectExtractedGibibytes = 8;
constexpr std::uint64_t kMaxProjectExtractedBytes = kMaxProjectExtractedGibibytes << 30;

// The first native git in an absolute PATH folder, then in a Git for Windows install folder. A relative PATH entry is
// skipped: it names a file in the Editor's current folder, which is the open project's root, or the launch folder at
// the project picker.
fs::path FindGitExecutable()
{
    std::vector<fs::path> folders = Platform::PathFolders({});
#if defined(_WIN32)
    folders.insert(folders.end(), {fs::path("C:/Program Files/Git/cmd"), fs::path("C:/Program Files (x86)/Git/cmd")});
#endif
    const std::vector<Platform::FoundProgram> found = Platform::FindPrograms("git", folders);
    const auto native = std::ranges::find(found, Platform::FoundProgramKind::Executable, &Platform::FoundProgram::Kind);
    return native != found.end() ? native->Path : fs::path();
}

// git marks pack files read-only; fs::remove_all refuses those on Windows.
// nofollow: a hostile repo could otherwise route the chmod through a symlink
// to a file outside the tree.
void RemoveTreeForce(const fs::path& root)
{
    std::error_code ec;
    if (!fs::exists(root, ec))
        return;
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
    {
        std::error_code permEc;
        fs::permissions(it->path(), fs::perms::owner_write,
                        fs::perm_options::add | fs::perm_options::nofollow, permEc);
    }
    fs::remove_all(root, ec);
    if (ec)
        Logger::Log::Warning("Project acquisition: could not remove '{}': {}",
                             PathToUtf8(root), ec.message());
}

bool RunGit(const fs::path& git, const std::vector<std::string>& args, std::string& outError)
{
    // The spawn calls link on every platform but fail with an opaque errno where the platform cannot create a process.
    if (!Platform::SupportsProcessCreation())
    {
        Logger::Log::Warning("Project acquisition: cannot run '{}' (no process creation on this platform).",
                             PathToUtf8(git));
        outError = "Could not start git.";
        return false;
    }
    ProcessLaunch launch;
    launch.Executable = PathToUtf8(git);
    launch.Arguments = args;
    CancellableShellProcess process;
    const ShellProcessResult result = process.Run(launch, {}, {});
    if (result.exitCode == ShellProcessResult::kNotStarted)
    {
        outError = "Could not start git.";
        return false;
    }
    if (result.exitCode != 0)
    {
        outError = result.stderrTail.empty()
            ? "git exited with code " + std::to_string(result.exitCode)
            : result.stderrTail;
        return false;
    }
    return true;
}

bool CopyTemplatePayload(const fs::path& templateDir, const fs::path& destination,
                         std::string& outError)
{
    std::error_code ec;
    if (!fs::is_directory(templateDir, ec))
    {
        outError = "Template folder not found: " + PathToUtf8(templateDir);
        return false;
    }
    for (fs::directory_iterator it(templateDir, ec), end; !ec && it != end; it.increment(ec))
    {
        // The per-template thumbnail is catalog art, not project content.
        std::error_code entryEc;
        if (it->is_regular_file(entryEc) && it->path().stem().string() == "thumbnail")
            continue;
        // Streamed, not fs::copy: the template is a preloaded read-only tree and
        // the destination may be OPFS, which has no permission bits to preserve.
        // A project holds no link into its template.
        if (!FileSystem::CopyTree(it->path(), destination / it->path().filename(), FileSystem::ExistingFiles::Replace,
                                  FileSystem::Links::Follow))
        {
            outError = "Copy failed: " + PathToUtf8(it->path().filename());
            return false;
        }
    }
    if (ec)
    {
        outError = "Copy failed: " + ec.message();
        return false;
    }
    return true;
}

// Moves what `from` holds into the folder `to`: fs::rename when possible (same volume), recursive copy otherwise.
// `to` itself stays, because it can be a link to another place.
bool MoveChildren(const fs::path& from, const fs::path& to, std::string& outError)
{
    std::error_code ec;
    std::vector<fs::path> children;
    for (fs::directory_iterator it(from, ec), end; !ec && it != end; it.increment(ec))
        children.push_back(it->path());
    for (size_t i = 0; i < children.size() && !ec; ++i)
    {
        const fs::path target = to / children[i].filename();
        fs::rename(children[i], target, ec);
        if (ec)
            fs::copy(children[i], target, fs::copy_options::recursive, ec);
    }
    if (ec)
        outError = "Move failed: " + ec.message();
    return !ec;
}

// Extracts the archive into destination. When innerRoot is non-empty, only the
// files under that archive-relative folder are extracted, with the prefix
// stripped (a manifest zip source's "path"). Every entry is tried; the error names the first
// entry that failed.
bool ExtractProjectArchive(ZipArchiveReader& archive, const fs::path& destination,
                           const std::string& innerRoot, std::string& outError)
{
    const std::string prefix = innerRoot.empty() ? std::string{} : innerRoot + "/";
    std::vector<ZipEntryExtraction> extractions;
    for (const std::string& name : archive.EntryNames())
    {
        if (name.starts_with(prefix))
            extractions.push_back({name, destination / PathFromUtf8(name.substr(prefix.size()))});
    }
    if (extractions.empty())
    {
        outError = innerRoot.empty() ? "The archive is empty."
                                     : "The archive has no folder '" + innerRoot + "'.";
        return false;
    }

    std::vector<ZipEntryFailure> failures;
    if (archive.ExtractEntries(extractions, failures, kMaxProjectExtractedBytes))
        return true;
    if (failures.front().PastSizeLimit)
    {
        outError = "The project is larger than " + std::to_string(kMaxProjectExtractedGibibytes) +
                   " GiB, the most an archive import writes. Extract the archive yourself, then import the "
                   "folder from the Folder tab.";
        return false;
    }
    outError = "Could not extract '" + failures.front().EntryName + "': " + failures.front().Message;
    return false;
}

void StampProjectSettings(const ProjectAcquireRequest& request, const fs::path& settingsFile)
{
    SettingsStore settings(settingsFile);
    std::string err;
    (void)settings.Load(&err);
    if (!request.DisplayName.empty())
        settings.SetString("project.displayName", request.DisplayName);
    const bool remoteOrigin = (request.Entry.Source.Type == ProjectSourceType::Git ||
                               request.Entry.Source.Type == ProjectSourceType::Zip) &&
                              !request.Entry.Source.Url.empty();
    if (remoteOrigin)
    {
        settings.SetString("project.origin.manifestId", request.Entry.Id);
        settings.SetString("project.origin.url", request.Entry.Source.Url);
        if (!request.Entry.Source.Ref.empty())
            settings.SetString("project.origin.ref", request.Entry.Source.Ref);
        if (!request.Entry.Source.Path.empty())
            settings.SetString("project.origin.path", request.Entry.Source.Path);
    }
    else if (request.Entry.Source.Type == ProjectSourceType::None ||
             request.Entry.Source.Type == ProjectSourceType::Local)
    {
        settings.SetString("project.template", request.Entry.Id);
    }
    std::string startupScene;
    if (!settings.TryGetString(kProjectStartupSceneKey, startupScene) || startupScene.empty())
    {
        startupScene = FindNewProjectStartupScene(request.Destination);
        if (!startupScene.empty())
            settings.SetString(kProjectStartupSceneKey, startupScene);
    }
    if (!settings.Save(&err))
        Logger::Log::Warning("Project acquisition: could not save project settings: {}", err);
}

} // namespace

ProjectAcquisition::ProjectAcquisition(JobSystem::WorkStealingThreadPool& jobSystem)
    : m_Channel(std::make_unique<JobSystem::JobChannel>(
          jobSystem, JobSystem::JobChannelDesc{.Name = "Project acquisition", .MaxRunning = 1}))
{
}

ProjectAcquisition::~ProjectAcquisition() = default;

bool ProjectAcquisition::IsGitAvailable()
{
    return !FindGitExecutable().empty();
}

bool ProjectAcquisition::Start(ProjectAcquireRequest request)
{
    bool expected = false;
    if (!m_Shared->Running.compare_exchange_strong(expected, true))
        return false;

    {
        std::lock_guard<std::mutex> lock(m_Shared->Mutex);
        m_Shared->Status = {ProjectAcquireState::Running, request.Destination, {}};
        m_Shared->StatusDirty = true;
    }

    // Resolve everything environment-dependent on the calling thread:
    // editor paths / preferences / getenv are not synchronized for
    // cross-thread access.
    WorkerContext context;
    context.StagingRoot = GetEditorGlobalPaths().communityCacheRoot / "staging";
    context.SettingsFile = GetEditorProjectPaths(request.Destination).projectSettingsFile;
    if (request.Entry.Source.Type == ProjectSourceType::Git)
        context.GitExecutable = FindGitExecutable();

    // A channel job, not a thread of its own: the shared state keeps the status
    // alive past this object, and a platform without transient threads
    // (Platform::SupportsTransientThreads) has no other way to run it.
    (void)m_Channel->Submit(
        [state = m_Shared, request = std::move(request),
         context = std::move(context)]() mutable {
            RunWorker(state, std::move(request), std::move(context));
        });
    return true;
}

bool ProjectAcquisition::Poll(ProjectAcquireStatus& outStatus)
{
    std::lock_guard<std::mutex> lock(m_Shared->Mutex);
    if (!m_Shared->StatusDirty)
        return false;
    m_Shared->StatusDirty = false;
    outStatus = m_Shared->Status;
    return true;
}

void ProjectAcquisition::PublishTo(SharedState& state, ProjectAcquireState status,
                                   const fs::path& destination, std::string error)
{
    {
        std::lock_guard<std::mutex> lock(state.Mutex);
        state.Status = {status, destination, std::move(error)};
        state.StatusDirty = true;
    }
    if (status != ProjectAcquireState::Running)
        state.Running.store(false);
}

void ProjectAcquisition::RunWorker(const std::shared_ptr<SharedState>& state,
                                   ProjectAcquireRequest request, WorkerContext context)
{
    DestinationFolder folder{.Path = request.Destination};
    try
    {
        Acquire(state, std::move(request), std::move(context), folder);
    }
    catch (const std::exception& exception)
    {
        Fail(*state, folder, std::string("The project could not be created: ") + exception.what());
    }
}

bool ProjectAcquisition::TakeEmptyFolder(DestinationFolder& folder, std::string& outError)
{
    // The creation itself tells who made the folder: a look before it can fail, and another program can make the
    // folder after the look.
    std::error_code ec;
    if (fs::create_directories(folder.Path, ec))
        folder.IsNew = true;
    if (ec)
    {
        outError = "Could not create the project folder: " + FileSystem::SystemReason(ec) + ".";
        return false;
    }
    if (fs::is_empty(folder.Path, ec))
        return true;
    outError = (ec ? "The system does not tell if the destination folder is empty: " + FileSystem::SystemReason(ec)
                   : std::string("The destination folder is not empty")) +
               ". Choose another name or another location.";
    return false;
}

bool ProjectAcquisition::BeginWriting(DestinationFolder& folder, std::string& outError)
{
    folder.HasProject = TakeEmptyFolder(folder, outError);
    return folder.HasProject;
}

void ProjectAcquisition::Fail(SharedState& state, const DestinationFolder& folder, std::string error)
{
    std::error_code ignored;
    if (folder.IsNew && folder.HasProject)
        RemoveTreeForce(folder.Path);
    else if (folder.IsNew)
        fs::remove(folder.Path, ignored); // Fails when files of somebody else are in it.
    PublishTo(state, ProjectAcquireState::Failed, folder.Path, std::move(error));
}

void ProjectAcquisition::Acquire(const std::shared_ptr<SharedState>& state, ProjectAcquireRequest request,
                                 WorkerContext context, DestinationFolder& folder)
{
    const fs::path& destination = request.Destination;
    std::error_code ec;
    std::string error;
    // Before a clone or a download, so that a folder that cannot take the project is refused at once.
    if (!TakeEmptyFolder(folder, error))
    {
        Fail(*state, folder, std::move(error));
        return;
    }

    switch (request.Entry.Source.Type)
    {
    case ProjectSourceType::None:
        if (!BeginWriting(folder, error))
        {
            Fail(*state, folder, std::move(error));
            return;
        }
        break;

    case ProjectSourceType::Local:
        if (!BeginWriting(folder, error) ||
            !CopyTemplatePayload(request.CatalogRoot / request.Entry.Source.Path, destination, error))
        {
            Fail(*state, folder, std::move(error));
            return;
        }
        break;

    case ProjectSourceType::Git:
    {
        if (context.GitExecutable.empty())
        {
            Fail(*state, folder,
                 "Cloning community projects requires Git. Install it from git-scm.com and retry.");
            return;
        }

        // Never let this git invocation block on an auth prompt: no terminal
        // prompt, no credential helper GUI. Community sources are public
        // http(s) repos; auth failures should fail fast with git's error.
#if defined(_WIN32)
        (void)_putenv("GIT_TERMINAL_PROMPT=0");
#else
        (void)setenv("GIT_TERMINAL_PROMPT", "0", 1);
#endif
        const std::vector<std::string> gitBase = {
            "-c", "core.longpaths=true", "-c", "credential.helper="};

        const std::string& subfolder = request.Entry.Source.Path;
        // Short path (git pack names inside can exceed MAX_PATH fast) that is
        // unique per editor instance so two editors can't clear each other's
        // in-progress clone.
        const fs::path staging = context.StagingRoot /
            (request.Entry.Id + "-" + std::to_string(Platform::GetCurrentProcessId()));
        RemoveTreeForce(staging);
        fs::create_directories(staging.parent_path(), ec);

        std::vector<std::string> cloneArgs = gitBase;
        cloneArgs.insert(cloneArgs.end(), {"clone", "--depth", "1"});
        if (!subfolder.empty())
        {
            cloneArgs.push_back("--filter=blob:none");
            cloneArgs.push_back("--sparse");
        }
        if (!request.Entry.Source.Ref.empty())
        {
            cloneArgs.push_back("--branch");
            cloneArgs.push_back(request.Entry.Source.Ref);
        }
        // "--" so a hostile url/ref can never be parsed as a git option; the
        // parser already restricts urls to http(s).
        cloneArgs.push_back("--");
        cloneArgs.push_back(request.Entry.Source.Url);
        cloneArgs.push_back(PathToUtf8(staging));

        if (!RunGit(context.GitExecutable, cloneArgs, error))
        {
            RemoveTreeForce(staging);
            Fail(*state, folder, "Clone failed: " + error);
            return;
        }
        if (!subfolder.empty())
        {
            std::vector<std::string> sparseArgs = gitBase;
            sparseArgs.insert(sparseArgs.end(),
                              {"-C", PathToUtf8(staging), "sparse-checkout", "set", "--",
                               subfolder});
            if (!RunGit(context.GitExecutable, sparseArgs, error))
            {
                RemoveTreeForce(staging);
                Fail(*state, folder, "Sparse checkout failed: " + error);
                return;
            }
        }

        RemoveTreeForce(staging / ".git");
        const fs::path contentRoot = subfolder.empty() ? staging : staging / subfolder;
        if (!fs::is_directory(contentRoot, ec) || fs::is_empty(contentRoot, ec))
        {
            RemoveTreeForce(staging);
            Fail(*state, folder,
                 subfolder.empty() ? "The repository is empty."
                                   : "The repository has no folder '" + subfolder + "'.");
            return;
        }

        if (!BeginWriting(folder, error) || !MoveChildren(contentRoot, destination, error))
        {
            RemoveTreeForce(staging);
            Fail(*state, folder, std::move(error));
            return;
        }
        RemoveTreeForce(staging);
        break;
    }

    case ProjectSourceType::Zip:
    {
        // A download is read from memory; an archive on disk is read in place.
        HttpClient::HttpResponse response;
        std::optional<ZipArchiveReader> archive;
        if (request.LocalArchivePath.empty())
        {
            response = HttpClient::Get(request.Entry.Source.Url, {}, {.MaxResponseBytes = kMaxProjectArchiveBytes});
            if (!response.success || response.statusCode != 200 || response.body.empty())
            {
                Fail(*state, folder,
                     "Download failed: " +
                         (response.error.empty() ? "HTTP " + std::to_string(response.statusCode)
                                                 : response.error));
                return;
            }
            archive = ZipArchiveReader::OpenMemory(std::as_bytes(std::span(response.body)), &error);
        }
        else
        {
            archive = ZipArchiveReader::OpenFile(request.LocalArchivePath, &error);
        }
        if (!archive || !BeginWriting(folder, error) ||
            !ExtractProjectArchive(*archive, destination, request.Entry.Source.Path, error))
        {
            Fail(*state, folder, std::move(error));
            return;
        }

        // Zips commonly wrap everything in one root folder (GitHub archive
        // downloads always do); collapse it so the project root is the
        // destination itself. Names can't collide — the wrapper was the
        // destination's only child.
        if (request.Entry.Source.Path.empty())
        {
            fs::directory_iterator it(destination, ec), end;
            if (!ec && it != end)
            {
                const fs::path onlyChild = it->path();
                const bool singleDirectory =
                    it->is_directory(ec) && (it.increment(ec), it == end);
                if (singleDirectory)
                {
                    std::vector<fs::path> children;
                    for (fs::directory_iterator childIt(onlyChild, ec), childEnd;
                         !ec && childIt != childEnd; childIt.increment(ec))
                        children.push_back(childIt->path());
                    for (const fs::path& child : children)
                    {
                        fs::rename(child, destination / child.filename(), ec);
                        if (ec)
                        {
                            Fail(*state, folder,
                                 "Could not restructure the extracted archive: " + ec.message());
                            return;
                        }
                    }
                    fs::remove(onlyChild, ec);
                    ec.clear();
                }
            }
        }
        break;
    }

    case ProjectSourceType::Unsupported:
        Fail(*state, folder, request.Entry.Source.RefusalReason);
        return;
    }

    fs::create_directories(destination / "Assets", ec);
    StampProjectSettings(request, context.SettingsFile);
    PublishTo(*state, ProjectAcquireState::Succeeded, destination, {});
}

} // namespace GameEngine::Editor
