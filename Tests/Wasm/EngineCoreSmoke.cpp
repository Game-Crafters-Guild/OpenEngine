// Headless engine-core smoke for the wasm target (web platform plan, Phase 4).
// Boots Foundation + Platform capabilities + JobSystem + ECS, unpacks a content
// archive held in memory as the web Player and the web library unpack a fetched
// one, copies a folder with the web build's own CopyTree, and prints one PASS line
// per subsystem; any failure prints FAIL and exits non-zero.
//
// Workers are sized by Platform::RecommendedWorkerCount(), as the engine sizes
// its own JobSystem: 0 on the single-threaded ABI (GE_WASM_SINGLE_THREAD), where
// the JobSystem runs inline; otherwise the main thread joins the workers via
// the participating Wait.

#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "FileSystem/Content/ContentArchive.h"
#include "FileSystem/Content/ContentArchiveWriter.h"
#include "FileSystem/FileSystem.h"
#include "JobSystem/JobCounter.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Platform/Capabilities.h"
#include "Platform/Thread.h"

#include <dirent.h>
#include <sys/stat.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace
{

// The count of entries that a listing gives before the storage fails it. Negative: no listing fails.
int s_EntriesBeforeFailure = -1;
// The storage fails a question about this path. Empty: it fails none.
std::string s_PathThatFails;
// The count of removals by a tree removal that the storage fails from now on.
int s_RemovalsThatFail = 0;

} // namespace

// The linker gives each call of readdir, stat, lstat and unlinkat to these functions (--wrap in CMakeLists.txt).
extern "C"
{
    dirent* __real_readdir(DIR* folder);
    dirent* __wrap_readdir(DIR* folder)
    {
        if (s_EntriesBeforeFailure == 0)
        {
            errno = EIO;
            return nullptr;
        }
        if (s_EntriesBeforeFailure > 0)
            --s_EntriesBeforeFailure;
        return __real_readdir(folder);
    }

    int __real_stat(const char* path, struct stat* result);
    int __wrap_stat(const char* path, struct stat* result)
    {
        if (s_PathThatFails.empty() || s_PathThatFails != path)
            return __real_stat(path, result);
        errno = EIO;
        return -1;
    }

    int __real_lstat(const char* path, struct stat* result);
    int __wrap_lstat(const char* path, struct stat* result)
    {
        if (s_PathThatFails.empty() || s_PathThatFails != path)
            return __real_lstat(path, result);
        errno = EIO;
        return -1;
    }

    int __real_unlinkat(int folder, const char* path, int flags);
    int __wrap_unlinkat(int folder, const char* path, int flags)
    {
        if (s_RemovalsThatFail == 0)
            return __real_unlinkat(folder, path, flags);
        --s_RemovalsThatFail;
        errno = EIO;
        return -1;
    }
}

namespace
{

struct Position
{
    float X = 0.0f;
    float Y = 0.0f;
    float Z = 0.0f;
};

struct Velocity
{
    float X = 0.0f;
    float Y = 0.0f;
    float Z = 0.0f;
};

constexpr std::uint32_t kJobCount = 64;
constexpr std::uint32_t kEntityCount = 4096;
constexpr float kDeltaTime = 0.5f;

[[noreturn]] void Fail(const char* what)
{
    std::printf("FAIL: %s\n", what);
    std::exit(1);
}

using Bytes = std::vector<std::uint8_t>;

Bytes ReadAll(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// Writes an archive of two files with the one writer, holds its bytes in memory as a fetch does, and unpacks
// them through the reader into MEMFS; a corrupt copy is refused with the archive's name.
void CheckContentArchiveUnpack()
{
    using GameEngine::FileSystem::ContentArchive;
    const std::filesystem::path written = "/tmp/written.gepak";
    const Bytes config = {'{', '}'};
    const Bytes shader(5000, 7);
    GameEngine::FileSystem::ContentArchiveWriter writer;
    writer.Add("game.config", {config});
    writer.Add("Assets/Shaders/a.wgsl", {shader});
    std::string error;
    if (!writer.Write(written, error))
        Fail(error.c_str());
    Bytes image = ReadAll(written);
    std::filesystem::remove(written);

    const std::filesystem::path fetched = "/tmp/fetched.gepak";
    const std::optional<std::size_t> files = ContentArchive::UnpackImage(image, [] {}, fetched, "/unpacked", error);
    if (!files)
        Fail(error.c_str());
    if (*files != 2 || ReadAll("/unpacked/game.config") != config || ReadAll("/unpacked/Assets/Shaders/a.wgsl") != shader)
        Fail("content archive unpacked other files or bytes");
    if (std::filesystem::exists(fetched))
        Fail("content archive image left in MEMFS after the unpack");

    image.back() ^= 0xFF; // The index's last byte: its hash no longer matches.
    if (ContentArchive::UnpackImage(image, [] {}, fetched, "/refused", error) ||
        error.find("fetched.gepak' is corrupt") == std::string::npos || std::filesystem::exists("/refused"))
        Fail("a corrupt content archive was not refused with its name");
    std::printf("PASS: ContentArchive %zu files unpacked from memory, a corrupt archive refused\n", *files);
}

void WriteText(const std::filesystem::path& path, const char* text)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

bool HasText(const std::filesystem::path& path, std::string_view text)
{
    const Bytes bytes = ReadAll(path);
    return std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()) == text;
}

// The web build copies the bytes in its own way, which no desktop test runs.
void CheckTreeCopy()
{
    using GameEngine::FileSystem::CopyTree;
    using GameEngine::FileSystem::ExistingFiles;
    const std::filesystem::path from = "/copy/from";
    const std::filesystem::path to = "/copy/to";
    WriteText(from / "Folder" / "kept.txt", "from");
    WriteText(from / "Folder" / "missing.txt", "from");
    WriteText(to / "Folder" / "kept.txt", "to");
    if (!CopyTree(from, to, ExistingFiles::Keep) || !HasText(to / "Folder" / "kept.txt", "to") ||
        !HasText(to / "Folder" / "missing.txt", "from"))
        Fail("a copy of the missing files changed a file that was there, or left one out");
    s_PathThatFails = to / "Folder" / "kept.txt";
    const bool isReported = !CopyTree(from, to, ExistingFiles::Keep);
    s_PathThatFails.clear();
    if (!isReported || !HasText(to / "Folder" / "kept.txt", "to"))
        Fail("a copy of the missing files wrote to a path whose state the storage did not give");
    if (!CopyTree(from, to) || !HasText(to / "Folder" / "kept.txt", "from"))
        Fail("a copy of a folder kept an old file");

    std::filesystem::remove(to / "Folder" / "kept.txt");
    std::filesystem::create_directories(to / "Folder" / "kept.txt");
    if (CopyTree(from, to, ExistingFiles::Keep) || !std::filesystem::is_empty(to / "Folder" / "kept.txt"))
        Fail("a copy of the missing files took a folder for the file of that name");

    // The entries "." and ".." and one more come before the failure.
    s_EntriesBeforeFailure = 3;
    const bool isCopied = CopyTree(from / "Folder", "/copy/cut", ExistingFiles::Keep);
    s_EntriesBeforeFailure = -1;
    const std::filesystem::directory_iterator cut("/copy/cut");
    if (isCopied || std::distance(cut, std::filesystem::directory_iterator()) != 1)
        Fail("a copy of a folder whose listing failed in the middle was taken for a whole one");
    std::filesystem::remove_all("/copy");
    std::printf("PASS: CopyTree keeps or replaces files, a folder in the way and a cut listing refused\n");
}

// The library of the web build removes what it can and gives no path. Its reason for a folder is only that the folder
// is not empty.
void CheckTreeRemoval()
{
    using GameEngine::FileSystem::RemoveTree;
    const std::filesystem::path tree = "/removal";
    const std::filesystem::path held = tree / "Folder" / "Below" / "held.txt";
    WriteText(held, "held");
    WriteText(tree / "Folder" / "a.txt", "goes");
    WriteText(tree / "Folder" / "z.txt", "goes");
    std::filesystem::permissions(held.parent_path(), std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::remove);
    const std::optional<GameEngine::FileSystem::StoppedRemoval> stopped = RemoveTree(tree);
    std::filesystem::permissions(held.parent_path(), std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add);
    if (!stopped || stopped->At != held || stopped->Reason != std::errc::permission_denied || !HasText(held, "held"))
        Fail("a removal of a folder did not give the file that stopped it with the reason for that file");

    // The storage fails the first removal and no later one.
    WriteText(tree / "Folder" / "a.txt", "goes");
    s_RemovalsThatFail = 1;
    const bool isRemoved = !RemoveTree(tree);
    s_RemovalsThatFail = 0;
    if (!isRemoved || std::filesystem::exists(tree))
        Fail("a removal of a folder stopped at a file that the storage removes");
    std::printf("PASS: RemoveTree gives the path that stops it, and starts again when that path goes\n");
}

} // namespace

int main()
{
    using namespace GameEngine;

    const std::uint32_t workerCount = Platform::RecommendedWorkerCount(Platform::WorkerPoolUse::Runtime);
    const bool multipleWindows = Platform::SupportsMultipleWindows();
    std::printf("EngineCoreSmoke: dynamicNativeModules=%d multipleWindows=%d workers=%u\n",
                Platform::SupportsDynamicNativeModules() ? 1 : 0,
                multipleWindows ? 1 : 0, workerCount);

    // Editor popups route on this: a browser has one canvas, so Window::Create
    // refuses the second window and a native tool window would never open.
#if defined(__EMSCRIPTEN__)
    if (Platform::CanBlockCurrentThread())
        Fail("the wasm main thread must participate in job waits");
    if (multipleWindows)
        Fail("SupportsMultipleWindows() is true on wasm; popups would open windows Window::Create refuses");
#else
    if (!multipleWindows)
        Fail("SupportsMultipleWindows() is false on a desktop build");
#endif

#if defined(GE_WASM_SINGLE_THREAD)
    // A worker on this ABI is a std::thread that cannot be created: the pool
    // (and EngineCore's, sized the same way) aborts in its constructor.
    if (workerCount != 0)
        Fail("RecommendedWorkerCount() asks for workers on the single-threaded ABI");
#endif
    JobSystem::WorkStealingThreadPool pool(workerCount);
    if (pool.IsInlineMode() != (workerCount == 0))
        Fail("JobSystem inline mode does not match worker count");

    // Parallel job batch joined from the main thread (participating Wait).
    std::atomic<std::uint64_t> jobSum{0};
    JobSystem::JobCounter counter;
    for (std::uint32_t i = 0; i < kJobCount; ++i)
    {
        pool.Run([i, &jobSum] { jobSum.fetch_add(i + 1, std::memory_order_relaxed); }, counter);
    }
    pool.Wait(counter);
    if (jobSum.load() != static_cast<std::uint64_t>(kJobCount) * (kJobCount + 1) / 2)
        Fail("job batch sum mismatch");
    std::printf("PASS: JobSystem %u jobs joined (workers=%u inline=%d)\n",
                kJobCount, workerCount, pool.IsInlineMode() ? 1 : 0);

    // ECS world: create entities, run a mutating query, verify with a read.
    ECS::World world(&pool);
    for (std::uint32_t i = 0; i < kEntityCount; ++i)
    {
        const float f = static_cast<float>(i);
        world.Create(Position{f, 0.0f, 0.0f}, Velocity{1.0f, 2.0f, 0.0f});
    }
    if (world.GetEntityCount() != kEntityCount)
        Fail("entity count mismatch after Create");

    world.Query<ECS::Read<Velocity>, ECS::Write<Position>>()
        .Each([](const Velocity& vel, Position& pos) {
            pos.X += vel.X * kDeltaTime;
            pos.Y += vel.Y * kDeltaTime;
        });

    std::uint32_t visited = 0;
    bool valuesOk = true;
    world.Query<ECS::Read<Position>>().Each([&](const Position& pos) {
        // X started at the entity index, so after one step it is index + 0.5.
        const float expectedY = 2.0f * kDeltaTime;
        if (pos.Y != expectedY)
            valuesOk = false;
        ++visited;
    });
    if (visited != kEntityCount)
        Fail("query visited wrong entity count");
    if (!valuesOk)
        Fail("query results wrong");
    std::printf("PASS: ECS %u entities created, queried, verified\n", kEntityCount);

    CheckContentArchiveUnpack();
    CheckTreeCopy();
    CheckTreeRemoval();

    std::printf("PASS: EngineCoreSmoke complete\n");
    return 0;
}
