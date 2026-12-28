// The file operations of the web build, under node, on each file system that a page runs on, with the files in memory:
//
//   node build/<preset>/bin/FileSystemSmoke.js        # WASMFS, the web editor's
//   node build/<preset>/bin/FileSystemSmokeMemfs.js   # emscripten's older one, the web library's and the web Player's
//
// Prints one PASS line for each behavior. A failure prints FAIL and exits non-zero.
#include "FileSystem/FileSystem.h"
#include "SmokeFiles.h"

#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace
{

namespace fs = std::filesystem;
using GameEngine::FileSystem::PublishFile;
using SmokeFiles::Read;
using SmokeFiles::Write;

const fs::path kRoot = "/file-system-smoke";

[[noreturn]] void Fail(const std::string& what)
{
    std::printf("FAIL: %s\n", what.c_str());
    std::fflush(stdout);
    // Not exit(), which waits for a lock that a stopped thread holds.
    std::_Exit(1);
}

void Pass(const char* what)
{
    std::printf("PASS: %s\n", what);
    std::fflush(stdout);
}

// A publication puts the new file in place of the old one and writes nothing into it. A reader that has the old file
// open shows that, so a tab that closes or a storage that is full leaves the old file whole too.
void CheckAReaderKeepsTheOldFile()
{
    // More than a stream reads ahead.
    constexpr std::size_t kBytes = std::size_t{256} * 1024;
    const fs::path target = kRoot / "level.scene";
    const fs::path temp = kRoot / "level.scene.tmp";
    const std::string oldContents(kBytes, 'a');
    const std::string newContents(kBytes, 'b');
    Write(target, oldContents);
    Write(temp, newContents);
    std::ifstream reader(target, std::ios::binary);
    std::string read(1, static_cast<char>(reader.get()));
    if (!PublishFile(temp, target))
        Fail("a file was not published over an existing one");
    read.append(std::istreambuf_iterator<char>(reader), std::istreambuf_iterator<char>());
    if (read != oldContents)
        Fail("the publication wrote into the old file: a reader that had it open read other bytes");
    if (Read(target) != newContents || fs::exists(temp))
        Fail("the published file does not hold the new bytes, or its temporary file is left");
    if (!PublishFile(target, target) || Read(target) != newContents)
        Fail("the publication of a file as itself changed it");
    Pass("a reader of the old file reads it to the end while a new one is published");
}

// A target that refuses the file stays as it is, and the temporary file goes.
void CheckARefusedPublication()
{
    const fs::path target = kRoot / "folder";
    const fs::path temp = kRoot / "folder.tmp";
    fs::create_directories(target);
    Write(target / "kept.bin", "kept");
    Write(temp, "new");
    std::string reason;
    if (PublishFile(temp, target, &reason) || reason.empty())
        Fail("a file was published over a folder, or the refusal has no reason");
    if (Read(target / "kept.bin") != "kept" || fs::exists(temp))
        Fail("a refused publication changed the target or left its temporary file");
    Pass("a refused publication keeps the target, removes its temporary file and gives the reason");
}

struct Move
{
    const char* From;
    const char* To;
    std::errc Refusal; // The default value for a move that is made.
};

// The folder of each move: a/deep, a/b/file, a/b/sub/, a/full/file, empty/ and file.
constexpr Move kMoves[] = {
    {"file", "a/b/moved", {}},
    {"a/b/file", "moved", {}},
    {"a/b/file", "a/full/file", {}},
    {"a/b", "empty", {}},
    {"a/b/sub", "a/sub", {}},
    {"none", "moved", std::errc::no_such_file_or_directory},
    {"file", "empty", std::errc::is_a_directory},
    {"a/b", "file", std::errc::not_a_directory},
    {"a/b", "a/full", std::errc::directory_not_empty},
    {"a/b/sub", "a", std::errc::directory_not_empty},
    {"a", "a/b/a", std::errc::invalid_argument},
};

void CheckTheMovesBetweenFolders()
{
    const fs::path root = kRoot / "moves";
    for (const Move& move : kMoves)
    {
        fs::create_directories(root / "a/b/sub");
        fs::create_directories(root / "a/full");
        fs::create_directories(root / "empty");
        for (const char* file : {"a/b/file", "a/full/file", "file"})
            Write(root / file, file);
        const std::string what = std::string("the move of ") + move.From + " to " + move.To;
        const bool isFile = fs::is_regular_file(root / move.From);
        std::error_code error;
        fs::rename(root / move.From, root / move.To, error);
        if (move.Refusal == std::errc{} ? static_cast<bool>(error) : error != move.Refusal)
            Fail(what + " gave: " + error.message());
        if (!error && (fs::exists(root / move.From) || !fs::exists(root / move.To) ||
                       (isFile && Read(root / move.To) != move.From)))
            Fail(what + " did not move it");
        fs::remove_all(root);
    }
    Pass("a file and a folder move between folders, and each wrong move is refused with its cause");
}

// Publishes files into `folder`, each with a look-up through the folders above it.
void PublishMany(const fs::path& folder, int thread)
{
    constexpr int kFiles = 200;
    for (int i = 0; i < kFiles; ++i)
    {
        const std::string contents = "contents-" + std::to_string(thread) + "-" + std::to_string(i);
        const fs::path target = folder / (contents + ".bin");
        const fs::path temp = folder / (contents + ".tmp");
        Write(temp, contents);
        if (!PublishFile(temp, target) || Read(target) != contents || fs::exists(temp))
            Fail("the publication of " + target.string());
    }
}

// Moves a file from `there` to `back` and again to `there`, many times.
void MoveToAndFro(const fs::path& there, const fs::path& back)
{
    constexpr int kMovesEachWay = 400;
    Write(there, "moving");
    for (int i = 0; i < kMovesEachWay; ++i)
    {
        std::error_code first;
        std::error_code second;
        fs::rename(there, back, first);
        fs::rename(back, there, second);
        if (first || second)
            Fail("the move of a file between two folders");
    }
}

// Moves a file down into `folder` and up out of it.
void MoveUpAndDown(const fs::path& folder)
{
    MoveToAndFro(folder.parent_path() / "moving.bin", folder / "moving.bin");
}

#if defined(__EMSCRIPTEN_PTHREADS__)
constexpr int kRefusedCalls = 2000;

// Moves `folder`/inner/most onto `folder`, which holds it, so it is not empty and stays.
void MoveOntoAFolderAbove(const fs::path& folder)
{
    for (int i = 0; i < kRefusedCalls; ++i)
    {
        std::error_code error;
        fs::rename(folder / "inner/most", folder, error);
        if (error != std::errc::directory_not_empty)
            Fail("a folder took the place of the one that holds it");
    }
}

// A removal locks the folder that holds `folder` and then `folder`, which is not empty and stays.
void RemoveAFullFolder(const fs::path& folder)
{
    for (int i = 0; i < kRefusedCalls; ++i)
    {
        std::error_code error;
        fs::remove(folder, error);
        if (error != std::errc::directory_not_empty)
            Fail("a folder that is not empty was removed");
    }
}

// Runs each work in a thread of its own. Renames that take their locks in another order than each other or than a
// look-up stop here.
void RunTogether(const std::vector<std::function<void()>>& works, const char* what)
{
    constexpr std::chrono::seconds kStopped{60};
    std::vector<std::thread> threads;
    std::vector<std::future<void>> done;
    for (const std::function<void()>& work : works)
    {
        std::packaged_task<void()> task(work);
        done.push_back(task.get_future());
        threads.emplace_back(std::move(task));
    }
    const auto deadline = std::chrono::steady_clock::now() + kStopped;
    for (const std::future<void>& thread : done)
        if (thread.wait_until(deadline) != std::future_status::ready)
            Fail(std::string("these threads wait for each other: ") + what);
    for (std::thread& thread : threads)
        thread.join();
    Pass(what);
}

void CheckThreadsInOneTree()
{
    const fs::path folder = kRoot / "cache/Tex";
    const fs::path inner = folder / "inner";
    fs::create_directories(inner / "most");
    std::vector<std::function<void()>> works;
    for (int t = 0; t < 2; ++t)
    {
        works.push_back([&folder, t] { PublishMany(folder, t); });
        works.push_back([&inner, t] { PublishMany(inner, t); });
    }
    works.push_back([&folder] { MoveUpAndDown(folder); });
    works.push_back([] { MoveUpAndDown(kRoot); }); // up to the root
    works.push_back([&folder] { MoveOntoAFolderAbove(folder); });
    works.push_back([&inner] { RemoveAFullFolder(inner); });
    RunTogether(works, "four publish 800 files while four move or remove a file or a folder above them");

    // Neither of two sibling folders is above the other, so their locks have an order only while one rename runs.
    const fs::path left = kRoot / "left/deep";
    const fs::path right = kRoot / "right/deep";
    fs::create_directories(left);
    fs::create_directories(right);
    works.clear();
    for (const char* name : {"one.bin", "two.bin"})
        works.push_back([&left, &right, name] { MoveToAndFro(left / name, right / name); });
    for (const char* name : {"three.bin", "four.bin"})
        works.push_back([&left, &right, name] { MoveToAndFro(right / name, left / name); });
    RunTogether(works, "four move files between two sibling folders in opposite directions");
}
#else
void CheckThreadsInOneTree()
{
    const fs::path folder = kRoot / "cache/Tex";
    fs::create_directories(folder);
    PublishMany(folder, 0);
    MoveUpAndDown(folder);
    MoveUpAndDown(kRoot);
    Pass("one thread publishes 200 files and moves a file through their folder");
}
#endif

} // namespace

int main()
{
    fs::remove_all(kRoot);
    fs::create_directories(kRoot);
    CheckAReaderKeepsTheOldFile();
    CheckARefusedPublication();
    CheckTheMovesBetweenFolders();
    CheckThreadsInOneTree();
    fs::remove_all(kRoot);
    Pass("FileSystemSmoke complete");
    return 0;
}
