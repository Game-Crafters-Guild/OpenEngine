// The start of the web editor copies its sample project into the browser's storage, one tab at a time, under node:
//
//   node build/<preset>/bin/SeedProjectSmoke.js
//
// The lock is a Web Lock of node, which has the browser's interface. Prints one PASS or FAIL line for each behavior and
// exits non-zero after a FAIL.
#include "FileSystem/AsyncFileLock.h"
#include "FileSystem/MarkedCopy.h"
#include "Platform/UnfinishedCopyMarker.h"

#include <emscripten/emscripten.h>
#include <fcntl.h>
#include <sys/stat.h>

#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>

namespace
{

// The storage does not find s_LostFolder in the next s_LostLookups questions about it.
std::string s_LostFolder;
int s_LostLookups = 0;

// The storage takes no content while this is true, but it makes folders and empty files.
bool s_IsStorageFull = false;

// The storage deletes no file while this is true.
bool s_KeepsEachFile = false;

// The storage does not give the text of a marker while this is true.
bool s_RefusesTheMarker = false;

} // namespace

// The linker gives each call of stat, open, fopen and remove to these functions (--wrap in CMakeLists.txt).
extern "C"
{
    int __real_stat(const char* path, struct stat* result);
    int __wrap_stat(const char* path, struct stat* result)
    {
        if (s_LostLookups == 0 || s_LostFolder != path)
            return __real_stat(path, result);
        --s_LostLookups;
        errno = ENOENT;
        return -1;
    }

    int __real_open(const char* path, int flags, ...);
    int __wrap_open(const char* path, int flags, ...)
    {
        if (s_RefusesTheMarker && std::filesystem::path(path).filename() == GameEngine::Platform::kUnfinishedCopyMarker)
        {
            errno = EACCES;
            return -1;
        }
        if ((flags & O_CREAT) == 0)
            return __real_open(path, flags);
        va_list rest;
        va_start(rest, flags);
        const mode_t mode = va_arg(rest, mode_t);
        va_end(rest);
        return __real_open(path, flags, mode);
    }

    std::FILE* __real_fopen(const char* path, const char* mode);
    std::FILE* __wrap_fopen(const char* path, const char* mode)
    {
        if (!s_IsStorageFull || mode[0] != 'w')
            return __real_fopen(path, mode);
        if (std::FILE* made = __real_fopen(path, mode))
            std::fclose(made);
        errno = ENOSPC;
        return nullptr;
    }

    int __real_remove(const char* path);
    int __wrap_remove(const char* path)
    {
        if (!s_KeepsEachFile)
            return __real_remove(path);
        errno = EACCES;
        return -1;
    }
}

// Another tab of the origin holds the lock `name` until EndOtherTab.
EM_JS(void, HoldLockInOtherTab, (const char* name), {
    globalThis.navigator.locks.request(UTF8ToString(name),
                                       () => new Promise((resolve) => { globalThis.endOtherTab = resolve; }));
});

EM_JS(void, EndOtherTab, (), { globalThis.endOtherTab(); });

EM_JS(void, RemoveWebLocks, (), {
    Object.defineProperty(globalThis.navigator, "locks", { value: undefined, configurable: true });
});

namespace
{

using GameEngine::FileSystem::AsyncFileLock;
using GameEngine::FileSystem::CopyMarker;
using GameEngine::FileSystem::CopySeedProject;
using GameEngine::FileSystem::ReadCopyMarker;
using GameEngine::FileSystem::SeedProjectCopy;

constexpr const char kLock[] = "/project/.seed-project.lock";
constexpr int kAnswerMilliseconds = 50;
constexpr int kEachLookup = 1000;

int s_Failures = 0;

void Report(bool isRight, const char* what)
{
    std::printf("%s: %s\n", isRight ? "PASS" : "FAIL", what);
    std::fflush(stdout);
    s_Failures += isRight ? 0 : 1;
}

void WriteText(const std::filesystem::path& file, const char* text)
{
    std::filesystem::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << text;
}

std::string ReadText(const std::filesystem::path& file)
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

void CheckALostLookup(int lostLookups, const char* what)
{
    const std::filesystem::path project = "/project/Sample";
    WriteText("/SeedProject/Sample/Main.scene", "seed");
    WriteText(project / "Main.scene", "edited");
    WriteText(project / "Mine.scene", "of the user");
    s_LostFolder = project.string();
    s_LostLookups = lostLookups;
    const SeedProjectCopy result = CopySeedProject("/SeedProject/Sample", project, /*replace*/ false);
    s_LostLookups = 0;
    Report(result != SeedProjectCopy::Copied && ReadText(project / "Main.scene") == "edited" &&
               ReadText(project / "Mine.scene") == "of the user",
           what);
}

// An empty folder would open as a project, so a copy that cannot start takes back its own folder and no other one.
void CheckAFullStorage()
{
    WriteText("/SeedProject/Sample/Main.scene", "seed");
    const std::filesystem::path made = "/project/Made";
    const std::filesystem::path empty = "/project/Empty";
    const std::filesystem::path unfinished = "/project/Unfinished";
    const std::filesystem::path edited = "/project/Edited";
    std::filesystem::create_directories(empty);
    WriteText(unfinished / GameEngine::Platform::kUnfinishedCopyMarker, GameEngine::Platform::kUnfinishedCopyText);
    WriteText(unfinished / "Main.scene", "se");
    WriteText(edited / "Main.scene", "edited");

    s_IsStorageFull = true;
    const SeedProjectCopy newCopy = CopySeedProject("/SeedProject/Sample", made, /*replace*/ false);
    const SeedProjectCopy copyInEmpty = CopySeedProject("/SeedProject/Sample", empty, /*replace*/ false);
    const SeedProjectCopy nextCopy = CopySeedProject("/SeedProject/Sample", unfinished, /*replace*/ false);
    const SeedProjectCopy replacement = CopySeedProject("/SeedProject/Sample", edited, /*replace*/ true);
    s_IsStorageFull = false;

    Report(newCopy == SeedProjectCopy::Failed && !std::filesystem::exists(made),
           "a copy into a full storage leaves no empty folder");
    Report(copyInEmpty == SeedProjectCopy::Failed && std::filesystem::is_directory(empty) &&
               std::filesystem::is_empty(empty),
           "a copy into a full storage keeps an empty folder that was there");
    Report(nextCopy == SeedProjectCopy::Failed &&
               (!std::filesystem::exists(unfinished) || ReadCopyMarker(unfinished) == CopyMarker::Whole),
           "a copy into a full storage leaves no part of a project without its marker");
    Report(replacement == SeedProjectCopy::Failed && ReadText(edited / "Main.scene") == "edited" &&
               !std::filesystem::exists(edited / GameEngine::Platform::kUnfinishedCopyMarker),
           "a replacement in a full storage keeps the old project and leaves no marker");
}

// The storage makes the marker of a replacement, but takes no text for it and does not delete it.
void CheckAMarkerThatStays()
{
    WriteText("/SeedProject/Sample/Main.scene", "seed");
    const std::filesystem::path project = "/project/Kept";
    WriteText(project / "Main.scene", "edited");
    s_IsStorageFull = s_KeepsEachFile = true;
    const SeedProjectCopy replacement = CopySeedProject("/SeedProject/Sample", project, /*replace*/ true);
    s_IsStorageFull = s_KeepsEachFile = false;
    const SeedProjectCopy nextStart = CopySeedProject("/SeedProject/Sample", project, /*replace*/ false);
    Report(replacement == SeedProjectCopy::Failed && nextStart == SeedProjectCopy::Kept &&
               std::filesystem::exists(project / GameEngine::Platform::kUnfinishedCopyMarker) &&
               ReadText(project / "Main.scene") == "edited",
           "an empty marker that the storage does not delete keeps the old project at the next start");
}

// The storage does not give the text of a marker in a folder that has a part of a project.
void CheckAMarkerThatCannotBeRead()
{
    WriteText("/SeedProject/Sample/Main.scene", "seed");
    const std::filesystem::path project = "/project/Unread";
    const std::filesystem::path marker = project / GameEngine::Platform::kUnfinishedCopyMarker;
    WriteText(marker, GameEngine::Platform::kUnfinishedCopyText);
    WriteText(project / "Main.scene", "part");
    s_RefusesTheMarker = true;
    const CopyMarker read = ReadCopyMarker(project);
    const SeedProjectCopy start = CopySeedProject("/SeedProject/Sample", project, /*replace*/ false);
    const SeedProjectCopy replacement = CopySeedProject("/SeedProject/Sample", project, /*replace*/ true);
    s_RefusesTheMarker = false;
    Report(read == CopyMarker::Unreadable && start == SeedProjectCopy::Failed &&
               replacement == SeedProjectCopy::Failed && ReadText(project / "Main.scene") == "part" &&
               ReadCopyMarker(project) == CopyMarker::Whole,
           "a folder whose marker cannot be read is not known as a project and stays as it is");
}

void CheckTheLock()
{
    HoldLockInOtherTab(kLock);
    emscripten_sleep(kAnswerMilliseconds);
    std::optional<AsyncFileLock> waiting(std::in_place, kLock);
    std::optional<AsyncFileLock> gone(std::in_place, kLock);
    std::optional<AsyncFileLock> next(std::in_place, kLock);
    emscripten_sleep(kAnswerMilliseconds);
    Report(!waiting->IsAnswered() && !waiting->IsLocked(), "a lock that another tab holds gets no answer");

    gone.reset();
    EndOtherTab();
    emscripten_sleep(kAnswerMilliseconds);
    Report(waiting->IsAnswered() && waiting->IsLocked() && !next->IsAnswered(),
           "one waiting tab gets the lock when the other one ends");

    waiting.reset();
    emscripten_sleep(kAnswerMilliseconds);
    Report(next->IsLocked(), "a question that was taken back does not keep the lock from the next one");
    next.reset();

    RemoveWebLocks();
    const AsyncFileLock refused(kLock);
    Report(refused.IsAnswered() && !refused.IsLocked() && !refused.FailureReason().empty(),
           "a browser without Web Locks refuses the lock and says why");
}

} // namespace

int main()
{
    CheckALostLookup(1, "a project that the storage does not find once stays as the user left it");
    CheckALostLookup(kEachLookup, "a project that the storage never finds stays as the user left it");
    CheckAFullStorage();
    CheckAMarkerThatStays();
    CheckAMarkerThatCannotBeRead();
    CheckTheLock();
    // With ASYNCIFY, the value that main returns after a wait does not reach node.
    std::exit(s_Failures == 0 ? 0 : 1);
}
