// What the file operations of the web build leave on a storage that is full, stops a read or refuses a move,
// under node:
//
//   node build/<preset>/bin/StorageFaultSmoke.js
//
// Prints one PASS or FAIL line for each behavior and exits non-zero after a FAIL.
#include "Core/StandardPaths.h"
#include "FaultyStorage.h"
#include "FileSystem/FileIdentity.h"
#include "FileSystem/FileRestorePoint.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "PageCodec.h"
#include "PageStore/PageStoreSerialization.h"
#include "PageStreaming/PageStore/PageStoreReader.h"
#include "PageStreaming/PageStore/PageStoreWriter.h"
#include "Platform/Shell.h"
#include "PlatformServices/PlatformProviderV1.h"
#include "SmokeFiles.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <future>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

// The save provider calls these two. The smoke gives it a folder, and no other process of a page can run.
std::filesystem::path GameEngine::StandardPaths::GameSavesRoot(std::string_view)
{
    return {};
}

bool GameEngine::Platform::IsProcessRunning(int)
{
    return false;
}

namespace
{

namespace fs = std::filesystem;
using GameEngine::FileSystem::CopyFileContents;
using GameEngine::FileSystem::CopyTree;
using GameEngine::FileSystem::PublishFile;
using GameEngine::FileSystem::ReplaceFileContents;
using SmokeFiles::Read;
using SmokeFiles::Write;

const fs::path kRoot = "/storage";
constexpr std::size_t kMegabyte = std::size_t{1024} * 1024;
constexpr std::size_t kSourceBytes = std::size_t{128} * 1024;
// A multiple of 4,096: only with that much free space does libc++ take a cut copy for a whole one.
constexpr std::size_t kHalf = kSourceBytes / 2;

int s_Failures = 0;

void Report(bool isRight, const std::string& what)
{
    std::printf("%s: %s\n", isRight ? "PASS" : "FAIL", what.c_str());
    std::fflush(stdout);
    s_Failures += isRight ? 0 : 1;
}

std::ptrdiff_t CountFiles()
{
    return std::distance(fs::directory_iterator(kRoot), fs::directory_iterator());
}

// Copies the only file to a new name; true when the call says that it failed and no new file is there.
bool FailsWithoutATarget(const std::string& contents)
{
    const fs::path from = kRoot / "from.bin";
    const bool isCopied = CopyFileContents(from, kRoot / "to.bin");
    return !isCopied && CountFiles() == 1 && fs::file_size(from) == contents.size();
}

void CheckACopyIntoAFullStorage(FaultyStorage& storage)
{
    const std::string contents(kSourceBytes, 'a');
    Write(kRoot / "from.bin", contents);
    storage.SetCapacity(kSourceBytes + kHalf);
    Report(FailsWithoutATarget(contents), "a copy that a full storage stops in the middle fails and leaves no target");
    storage.SetCapacity(2 * kSourceBytes - 1);
    Report(FailsWithoutATarget(contents), "a copy whose last byte has no room fails and leaves no target");
}

void CheckACopyOfAFileThatStopsARead(FaultyStorage& storage)
{
    const std::string contents(kSourceBytes, 'a');
    Write(kRoot / "from.bin", contents);
    storage.SetReadableBytes(kHalf);
    Report(FailsWithoutATarget(contents), "a copy whose source stops a read in the middle fails and leaves no target");
}

// The source is replaced after the copy has read its first part. Safari then gives the last part of the new file.
void CheckACopyOfAFileThatIsReplaced(FaultyStorage& storage)
{
    const fs::path from = kRoot / "from.bin";
    const std::string newContents(kSourceBytes, 'b');
    Write(from, std::string(kSourceBytes, 'a'));
    storage.SetReadsOnInTheNewFile(true);
    storage.RunBeforeTheNextRead(
        [&] { storage.RunBeforeTheNextRead([&] { (void)ReplaceFileContents(from, newContents); }); });
    Report(FailsWithoutATarget(newContents), "a copy whose source is replaced in the middle fails and leaves no target");
    Report(CopyFileContents(from, kRoot / "to.bin") && Read(kRoot / "to.bin") == newContents,
           "the next copy of that file is whole");
}

// A file that is written in place is short until its last byte is in it.
void CheckACopyOfAFileThatGetsShorter(FaultyStorage& storage)
{
    const fs::path from = kRoot / "from.bin";
    Write(from, std::string(kSourceBytes, 'a'));
    storage.RunBeforeTheNextRead([&] { storage.RunBeforeTheNextRead([&] { fs::resize_file(from, 1); }); });
    Report(FailsWithoutATarget("a"), "a copy whose source gets shorter in the middle fails and leaves no target");
}

void CheckACopyOverAnOldFile(FaultyStorage& storage)
{
    const std::string contents(kSourceBytes, 'a');
    const fs::path to = kRoot / "to.bin";
    Write(kRoot / "from.bin", contents);
    Write(to, "old");
    storage.SetCapacity(kSourceBytes + kHalf);
    const bool isCopied = CopyFileContents(kRoot / "from.bin", to);
    Report(!isCopied && Read(to) == "old" && CountFiles() == 2, "a copy that a full storage stops keeps the old file");
    storage.SetCapacity(FaultyStorage::kUnlimited);
    Report(CopyFileContents(kRoot / "from.bin", to) && Read(to) == contents && CountFiles() == 2,
           "a copy replaces the old file");
}

void CheckAFolderIntoAFullStorage(FaultyStorage& storage)
{
    const std::string contents(kHalf, 'a');
    fs::create_directories(kRoot / "Trees/Bark");
    for (const char* file : {"Trees/Bark/a.png", "Trees/b.png", "Trees/c.png"})
        Write(kRoot / file, contents);
    // Room for one of the three files and a half.
    storage.SetCapacity(4 * kHalf + kHalf / 2);
    using GameEngine::FileSystem::ExistingFiles;
    for (const ExistingFiles existing : {ExistingFiles::Replace, ExistingFiles::Refuse})
    {
        const bool isCopied = CopyTree(kRoot / "Trees", kRoot / "Forest", existing);
        Report(!isCopied && CountFiles() == 1 && fs::exists(kRoot / "Trees/c.png"),
               "a copy of a folder that a full storage stops leaves no new folder");
    }
}

// Without its check, such a copy does not end.
void CheckAFolderIntoItself(FaultyStorage&)
{
    const fs::path folder = kRoot / "Trees";
    fs::create_directories(folder / "Bark");
    Write(folder / "a.png", "a");
    fs::create_directory_symlink(folder / "Bark", kRoot / "Link");
    const bool isCopied = CopyTree(folder, folder / "Bark/New") || CopyTree(folder, kRoot / "Link/New") ||
                          CopyTree(folder, kRoot / "Absent/../Trees/New") || CopyTree(folder, folder);
    Report(!isCopied && fs::is_empty(folder / "Bark") && !fs::exists(folder / "New"),
           "a folder is not copied into itself, also not through a link");
    const fs::path beside = kRoot / "Trees2";
    Report(CopyTree(folder, beside) && Read(beside / "a.png") == "a" && fs::exists(beside / "Bark"),
           "a folder is copied beside itself");
}

void CheckWholeCopies(FaultyStorage& storage)
{
    bool isRight = true;
    for (const std::size_t size : {std::size_t{0}, std::size_t{1}, kHalf, kHalf + 1, kSourceBytes})
    {
        std::string contents(size, 'a');
        if (size > 0)
            contents.back() = 'z';
        Write(kRoot / "from.bin", contents);
        storage.SetCapacity(2 * size);
        const bool isCopied = CopyFileContents(kRoot / "from.bin", kRoot / "to.bin");
        isRight = isCopied && Read(kRoot / "to.bin") == contents && isRight;
        storage.SetCapacity(FaultyStorage::kUnlimited);
        fs::remove(kRoot / "to.bin");
    }
    Report(isRight, "a copy that has room for its last byte is whole, also an empty one");
}

// A save needs room for the new file beside the old one, and for nothing else.
void CheckSavesInASmallStorage(FaultyStorage& storage)
{
    const fs::path scene = kRoot / "level.scene";
    const std::string larger(3 * kMegabyte, 'b');
    Write(scene, std::string(kMegabyte, 'a'));
    storage.SetCapacity(5 * kMegabyte);
    Report(ReplaceFileContents(scene, larger) && Read(scene) == larger && CountFiles() == 1,
           "a save of 3 MB over 1 MB in a storage of 5 MB is whole");
    std::string reason;
    const bool isSaved = ReplaceFileContents(scene, std::string(3 * kMegabyte, 'c'), &reason);
    Report(!isSaved && Read(scene) == larger && CountFiles() == 1 &&
               reason == "the browser's storage for this site is full; the file is as it was",
           "a save with no room beside the old file keeps that file whole, leaves no temporary file and says why");
}

void CheckARefusedMove(FaultyStorage& storage)
{
    const fs::path target = kRoot / "level.scene";
    const fs::path temp = kRoot / "level.scene.tmp";
    Write(target, "old");
    Write(temp, "new");
    storage.SetRefusesMoves(true);
    std::string reason;
    const bool isPublished = PublishFile(temp, target, &reason);
    Report(!isPublished && reason.ends_with("for example in another tab; the file is as it was") && Read(target) == "old" &&
               CountFiles() == 1,
           "a refused publication keeps the old file, removes the temporary one and gives the reason");
    storage.SetRefusesMoves(false);
    Write(temp, "new");
    Report(PublishFile(temp, target) && Read(target) == "new" && CountFiles() == 1,
           "the next publication of that file works");
}

// The browser removes the old file and then fails, so the temporary file is the only whole one.
void CheckAMoveHalfDone(FaultyStorage& storage)
{
    const fs::path target = kRoot / "level.scene";
    const fs::path temp = kRoot / "level.scene.tmp";
    Write(target, "old");
    Write(temp, "new");
    storage.SetMovesHalfDone(1);
    Report(PublishFile(temp, target) && Read(target) == "new" && CountFiles() == 1,
           "a publication that the browser leaves half done is done at the second try");
    Write(temp, "newer");
    storage.SetMovesHalfDone(2);
    std::string reason;
    const bool isPublished = PublishFile(temp, target, &reason);
    Report(!isPublished && Read(temp) == "newer" && reason.find(temp.string()) != std::string::npos,
           "a publication that the browser leaves half done two times keeps the new file and names it");
    Report(ReplaceFileContents(target, "next") && Read(target) == "next" && CountFiles() == 1,
           "the next save of that file works and leaves only that file");
    fs::remove(target);
    Write(temp, "first");
    storage.SetMovesHalfDone(1);
    Report(!PublishFile(temp, target, &reason) && CountFiles() == 0 && reason.ends_with("; no file was written"),
           "a first publication that fails leaves no temporary file and does not speak of an old one");
}

// A reader of the page keeps the file open that the browser removes: the file still gives its size, and no byte.
void CheckAMoveHalfDoneDuringARead(FaultyStorage& storage)
{
    const fs::path target = kRoot / "level.scene";
    const fs::path temp = kRoot / "level.scene.tmp";
    for (const std::string old : {"old", ""})
    {
        const std::string read = old.empty() ? "a read of an empty file" : "a read";
        Write(target, old);
        Write(temp, "new");
        {
            const GameEngine::SharedFileReader reader(target);
            storage.SetMovesHalfDone(1);
            Report(PublishFile(temp, target) && Read(target) == "new" && CountFiles() == 1,
                   "a publication that is left half done during " + read + " is done at the second try");
        }
        fs::remove(target);
        Write(target, old);
        Write(temp, "newer");
        {
            const GameEngine::SharedFileReader reader(target);
            storage.SetMovesHalfDone(2);
            std::string reason;
            const bool isPublished = PublishFile(temp, target, &reason);
            Report(!isPublished && Read(temp) == "newer" && reason.find(temp.string()) != std::string::npos,
                   "a publication that is left half done two times during " + read + " keeps the new file and names it");
        }
        Report(ReplaceFileContents(target, "next") && Read(target) == "next" && CountFiles() == 1,
               "and the next save of that file works and leaves only that file");
        fs::remove(target);
    }
}

std::string ReadAsTheEditor(const fs::path& file)
{
    GameEngine::String text;
    return GameEngine::ReadFileTextShared(file, text) ? std::string(text) : "no text";
}

// A save that the browser leaves half done two times, so that the temporary file has the only whole contents.
std::string SaveAndLose(FaultyStorage& storage, const fs::path& file, const std::string& contents)
{
    storage.SetMovesHalfDone(2);
    std::string reason;
    (void)ReplaceFileContents(file, contents, &reason);
    return reason;
}

// The page itself puts the newest contents back, so a reader or a save after the loss finds a whole file.
void CheckALostFileComesBack(FaultyStorage& storage)
{
    const fs::path target = kRoot / "level.scene";
    Write(target, "old");
    SaveAndLose(storage, target, "new");
    Report(ReadAsTheEditor(target) == "new" && CountFiles() == 1,
           "the next read of a file that the browser lost gets the new contents, and the file has its name again");

    SaveAndLose(storage, target, "newer");
    storage.SetRefusesMoves(true);
    std::string reason;
    const bool isSaved = ReplaceFileContents(target, "newest", &reason);
    Report(!isSaved && reason.find("another tab; the file is empty or can no longer be read") != std::string::npos,
           "a save of a lost file that is refused too does not say that the file is as it was");
    storage.SetRefusesMoves(false);
    Report(ReadAsTheEditor(target) == "newest" && CountFiles() == 1, "and the next read gets the contents of that save");
}

// The names of two temporary files do not tell which one is newer: the number of the thread comes before the counter, and
// it has another length in each thread.
void CheckTheLaterOfTwoLostSavesComesBack(FaultyStorage& storage)
{
    const fs::path target = kRoot / "level.scene";
    const fs::path longName = kRoot / "level.scene.ge-42-123456-9.tmp";
    const fs::path shortName = kRoot / "level.scene.ge-42-77-10.tmp";
    for (const auto& [earlier, later] : {std::pair(longName, shortName), std::pair(shortName, longName)})
    {
        Write(target, "old");
        Write(earlier, "earlier");
        Write(later, "later");
        storage.SetMovesHalfDone(2);
        const bool isEarlierSaved = PublishFile(earlier, target);
        storage.SetRefusesMoves(true);
        const bool isLaterSaved = PublishFile(later, target);
        storage.SetRefusesMoves(false);
        Report(!isEarlierSaved && !isLaterSaved && ReadAsTheEditor(target) == "later" && CountFiles() == 1,
               "of two saves that the browser loses, the later one comes back: " + later.filename().string());
        fs::remove(target);
    }
}

// While the storage also refuses the move back, only the name tells that the file was there. Code that takes it for a
// missing file writes over it.
void CheckALostFileIsNotAbsent(FaultyStorage& storage)
{
    using GameEngine::OptionalFileRead;
    using GameEngine::FileSystem::IsNameTaken;
    const fs::path settings = kRoot / "settings.json";
    GameEngine::String text;
    Report(GameEngine::ReadOptionalFileText(settings, text) == OptionalFileRead::Absent && !IsNameTaken(settings),
           "a file that no save wrote is absent, and its name is free");
    Write(settings, "old");
    SaveAndLose(storage, settings, "new");
    storage.SetRefusesMoves(true);
    Report(GameEngine::ReadOptionalFileText(settings, text) == OptionalFileRead::Unreadable && text.empty() &&
               IsNameTaken(settings),
           "a file that the browser lost is not absent, and its name is not free");
    storage.SetRefusesMoves(false);
    Report(GameEngine::ReadOptionalFileText(settings, text) == OptionalFileRead::Whole && text == "new",
           "and the next read of it gets the new contents");
}

void CheckACopyOfALostFile(FaultyStorage& storage)
{
    const fs::path scene = kRoot / "level.scene";
    const fs::path copy = kRoot / "level (1).scene";
    Write(scene, "old");
    SaveAndLose(storage, scene, "new");
    Report(GameEngine::FileSystem::CopyFileContents(scene, copy) && Read(copy) == "new" && Read(scene) == "new" &&
               CountFiles() == 2,
           "a copy of a file that the browser lost has the new contents, and the file has its name again");
}

// The list of a folder does not have the name of a lost file, so a copy that only follows the list leaves the file out.
void CheckACopyOfAFolderWithALostFile(FaultyStorage& storage)
{
    const fs::path level = kRoot / "level";
    const fs::path refused = kRoot / "level (1)";
    const fs::path copy = kRoot / "level (2)";
    fs::create_directory(level);
    Write(level / "level.scene", "old");
    SaveAndLose(storage, level / "level.scene", "new");
    storage.SetRefusesMoves(true);
    Report(!GameEngine::FileSystem::CopyTree(level, refused),
           "a copy of a folder with a file that stays lost fails");
    storage.SetRefusesMoves(false);
    Report(GameEngine::FileSystem::CopyTree(level, copy) && Read(copy / "level.scene") == "new" &&
               std::distance(fs::directory_iterator(copy), fs::directory_iterator()) == 1,
           "a copy of a folder with a file that the browser lost has the new contents of that file");

    SaveAndLose(storage, level / "level.scene", "");
    Report(GameEngine::FileSystem::CopyTree(level, kRoot / "level (3)"),
           "a copy of a folder with a lost file whose new contents are empty works at the first try");
}

void CheckTheFactsOfALostFile(FaultyStorage& storage)
{
    const fs::path scene = kRoot / "level.scene";
    Write(scene, "old");
    SaveAndLose(storage, scene, "newer");
    const std::optional<GameEngine::FileSystem::FileFacts> facts = GameEngine::FileSystem::ReadFileFacts(scene);
    Report(facts && facts->Size == 5 && Read(scene) == "newer" && CountFiles() == 1,
           "the facts of a file that the browser lost are those of its new contents, and the file has its name again");
}

// Create Prefab over a file keeps it first, and takes its own write back when a later step fails.
void CheckARestorePointOfALostFile(FaultyStorage& storage)
{
    const fs::path prefab = kRoot / "door.prefab";
    Write(prefab, "old");
    SaveAndLose(storage, prefab, "new");
    GameEngine::FileSystem::FileRestorePoint point;
    std::string reason;
    std::error_code error;
    const bool isKept = point.Capture(prefab, reason) && point.HadFile();
    Report(isKept && ReplaceFileContents(prefab, "newest") && point.Restore(error) && Read(prefab) == "new" &&
               CountFiles() == 1,
           "a file that the browser lost can be replaced, and the restore gives its last contents");
}

// A game asks for the facts of each save to show its menu, and starts a new game in a slot that is free.
void CheckAGameSaveThatTheBrowserLoses(FaultyStorage& storage)
{
    constexpr GE_PS_Str kSlot{"slot1", 5};
    constexpr GE_PS_Str kName{"game.sav", 8};
    constexpr std::array<std::uint8_t, 3> kOld{1, 2, 3};
    constexpr std::array<std::uint8_t, 5> kNew{1, 2, 3, 4, 5};
    const std::string root = (kRoot / "saves").string();
    const GE_PlatformProviderV1& provider = *GE_GetPlatformProviderV1();
    GE_PS_ConfigV1 config{};
    config.saveRoot = {root.c_str(), static_cast<std::uint32_t>(root.size())};
    GE_PS_FileInfoV1 info{};
    Report(provider.Initialize(&config) == GE_PS_Ok &&
               provider.GetFileInfo(kSlot, kName, &info) == GE_PS_NotFound &&
               provider.WriteFile(kSlot, kName, kOld.data(), kOld.size()) == GE_PS_Ok,
           "a slot with no save is free");

    const auto loseTheSave = [&] {
        storage.SetMovesHalfDone(2);
        return provider.WriteFile(kSlot, kName, kNew.data(), kNew.size()) == GE_PS_IOError;
    };
    const bool isLost = loseTheSave();
    storage.SetRefusesMoves(true);
    Report(isLost && provider.GetFileInfo(kSlot, kName, &info) == GE_PS_IOError &&
               provider.DeleteFile(kSlot, kName) == GE_PS_IOError,
           "a slot whose save stays lost is not free");
    storage.SetRefusesMoves(false);
    Report(provider.GetFileInfo(kSlot, kName, &info) == GE_PS_Ok && info.sizeBytes == kNew.size(),
           "a slot whose save the browser lost shows the new save");
    Report(loseTheSave() && provider.DeleteFile(kSlot, kName) == GE_PS_Ok &&
               provider.GetFileInfo(kSlot, kName, &info) == GE_PS_NotFound && fs::is_empty(kRoot / "saves" / "slot1"),
           "a save that the browser lost can be deleted");
    provider.Shutdown();
}

// Another thread reads the file while the save that loses it moves it.
void CheckAReadDuringASaveThatTheBrowserLoses(FaultyStorage& storage)
{
#ifdef __EMSCRIPTEN_PTHREADS__
    constexpr std::chrono::milliseconds kTimeToReachTheFile{200};
    const fs::path scene = kRoot / "level.scene";
    Write(scene, "old");
    std::promise<void> isStarted;
    std::future<std::string> read;
    storage.RunAtTheNextMove([&] {
        read = std::async(std::launch::async, [&] {
            isStarted.set_value();
            return ReadAsTheEditor(scene);
        });
        isStarted.get_future().wait();
        std::this_thread::sleep_for(kTimeToReachTheFile);
    });
    SaveAndLose(storage, scene, "new");
    Report(read.get() == "new" && CountFiles() == 1,
           "a read that begins in the middle of a save that the browser loses gets the new contents");
#else
    (void)storage; // no other thread can read during a save
#endif
}

void CheckALostFileInAFullStorage(FaultyStorage& storage)
{
    const fs::path target = kRoot / "level.scene";
    const std::string newContents(3 * kMegabyte, 'b');
    Write(target, std::string(kMegabyte, 'a'));
    storage.SetCapacity(5 * kMegabyte);
    SaveAndLose(storage, target, newContents);
    std::string reason;
    const bool isSaved = ReplaceFileContents(target, std::string(3 * kMegabyte, 'c'), &reason);
    Report(!isSaved && reason == "the browser's storage for this site is full; the file is as it was" &&
               Read(target) == newContents && CountFiles() == 1,
           "a save with no room beside the contents of a lost file leaves them whole under the name of the file");
    Report(ReplaceFileContents(target, std::string(2 * kMegabyte, 'd')) && CountFiles() == 1,
           "and a save that has room works");
}

void CheckAMoveFromAnotherStorage(FaultyStorage&)
{
    const fs::path outside = "/outside.bin";
    const fs::path target = kRoot / "level.scene";
    Write(outside, "outside");
    Write(target, "old");
    std::error_code error;
    fs::rename(outside, target, error);
    Report(error == std::errc::cross_device_link && Read(outside) == "outside" && Read(target) == "old",
           "a move between two storages is refused, and both files stay");
    fs::remove(outside);
}

struct RefusedRename
{
    fs::path From;
    fs::path To;
    std::errc Refusal;
};

// WasmfsRename_Web.cpp takes the place of WASMFS's own rename, so it makes the checks of that one.
void CheckTheRefusalsOfTheRename(FaultyStorage&)
{
    constexpr std::size_t kTooLongForAName = 256;
    const fs::path file = kRoot / "level.scene";
    const fs::path closed = kRoot / "closed";
    Write(file, "text");
    fs::create_directory(closed);
    fs::permissions(closed, fs::perms::owner_read | fs::perms::owner_exec);
    const RefusedRename renames[] = {
        {file, kRoot / std::string(kTooLongForAName, 'n'), std::errc::filename_too_long},
        {file, closed / "level.scene", std::errc::permission_denied},
        {"/", kRoot / "moved", std::errc::device_or_resource_busy},
    };
    for (const RefusedRename& rename : renames)
    {
        std::error_code error;
        fs::rename(rename.From, rename.To, error);
        Report(error == rename.Refusal && Read(file) == "text",
               "a rename is refused with: " + std::make_error_code(rename.Refusal).message());
    }
    fs::permissions(closed, fs::perms::owner_all);
}

// The file is replaced after the read opened it and took its size.
void CheckReadsDuringAPublication(FaultyStorage& storage, const std::string& browser)
{
    const fs::path target = kRoot / "level.scene";
    const fs::path temp = kRoot / "level.scene.tmp";
    const std::string newContents(2 * kMegabyte, 'b');
    const auto start = [&] {
        Write(target, std::string(kMegabyte, 'a'));
        Write(temp, newContents);
        storage.RunBeforeTheNextRead([&] { PublishFile(temp, target); });
    };
    start();
    GameEngine::String text;
    const bool isTextRead = GameEngine::ReadFileTextShared(target, text);
    Report(isTextRead && text == newContents,
           "a read of a text that a publication replaces gives the whole new text, as in " + browser);
    start();
    GameEngine::ByteBuffer bytes;
    const bool areBytesRead = GameEngine::ReadFileBytesShared(target, bytes);
    Report(areBytesRead && bytes.Size() == newContents.size() &&
               std::memcmp(bytes.Data(), newContents.data(), newContents.size()) == 0,
           "a read of bytes that a publication replaces gives all the new bytes, as in " + browser);
    start();
    const GameEngine::SharedFileReader reader(target);
    char first = 0;
    Report(reader.ReadAt(0, &first, sizeof(first)) < 0,
           "a read at an offset of a file that a publication replaces is refused, as in " + browser);
}

void CheckAReadDuringAPublication(FaultyStorage& storage)
{
    CheckReadsDuringAPublication(storage, "Chromium and Firefox");
    storage.SetReadsOnInTheNewFile(true);
    CheckReadsDuringAPublication(storage, "Safari");
}

// Two publications in a row, each after an open of the same read: more than a read follows.
void CheckAReadDuringTwoPublications(FaultyStorage& storage)
{
    const fs::path target = kRoot / "level.scene";
    const auto publish = [&target](char letter) { (void)ReplaceFileContents(target, std::string(kMegabyte, letter)); };
    publish('a');
    storage.RunBeforeTheNextRead([&] {
        publish('b');
        storage.RunBeforeTheNextRead([&] { publish('c'); });
    });
    GameEngine::String text;
    const bool isRead = GameEngine::ReadFileTextShared(target, text);
    Report(!isRead && text.empty(), "a read that two publications refuse fails and gives no text");
}

namespace pages = GameEngine::PageStreaming;

// A page store of one level with `pageCount` pages, 0 or 1.
pages::PageStoreLayout SmallPageStoreLayout(GameEngine::uint64 key, GameEngine::uint8 pageCount)
{
    constexpr GameEngine::uint32 kSamplesOfOnePage = 33;
    pages::PageStoreHeader header;
    header.SamplesX = kSamplesOfOnePage;
    header.SamplesZ = kSamplesOfOnePage;
    header.StepPerLevel.fill(1.0f);
    header.Key = key;
    return pages::MakePageStoreLayout(header, std::array{pageCount});
}

std::string EmptyPageStore(GameEngine::uint64 key)
{
    const std::vector<GameEngine::uint8> bytes = pages::SerializePageStoreHead(SmallPageStoreLayout(key, 0));
    return {bytes.begin(), bytes.end()};
}

void CheckAnOpenOfAPageStoreDuringASave(FaultyStorage& storage)
{
    const fs::path file = kRoot / "planet.gepage";
    for (const bool readsOn : {false, true})
    {
        storage.SetReadsOnInTheNewFile(readsOn);
        Write(file, EmptyPageStore(1));
        storage.RunBeforeTheNextRead([&] { (void)ReplaceFileContents(file, EmptyPageStore(2)); });
        pages::PageStoreReader store;
        const std::string refusal = store.Open(file, pages::PageFieldKind::Height);
        Report(refusal.empty() && store.Layout().Header.Key == 2,
               std::string("a page store that a save replaces during its open is opened again, as in ") +
                   (readsOn ? "Safari" : "Chromium and Firefox"));
    }
}

// The sculpt of a planet is saved with the writer of a page store.
void CheckAPageStoreThatTheBrowserLoses(FaultyStorage& storage)
{
    const fs::path file = kRoot / "planet.gepage";
    Write(file, EmptyPageStore(1));
    pages::PageStoreWriter writer;
    const pages::PageStoreLayout layout = SmallPageStoreLayout(2, 1);
    const pages::EncodedPage page{.Bytes = std::vector<GameEngine::uint8>(layout.StoredBytes({}))};
    const bool isWritten = writer.Create(file, layout).empty() && writer.WritePage({}, page);
    storage.SetMovesHalfDone(2);
    const std::string refusal = writer.Finish();
    Report(isWritten && refusal.find("its newest contents are whole in") != std::string::npos,
           "a page store that the browser loses at the end of its save says where its new pages are");
    pages::PageStoreReader store;
    Report(store.Open(file, pages::PageFieldKind::Height).empty() && store.Layout().Header.Key == 2 &&
               store.Layout().Entries.size() == 1 && CountFiles() == 1,
           "and its next open finds the new pages");
}

// A patch moves the store aside. When it is abandoned, the store goes back over the one that another program made there.
void CheckAnAbandonedPatchThatTheBrowserLoses(FaultyStorage& storage)
{
    const fs::path file = kRoot / "terrain.gepage";
    Write(file, EmptyPageStore(1));
    pages::PageStoreWriter writer;
    const bool isOpen = writer.OpenForPatch(file, file, SmallPageStoreLayout(1, 0)).empty();
    Write(file, EmptyPageStore(2));
    storage.SetMovesHalfDone(2);
    writer.Abandon();
    pages::PageStoreReader store;
    Report(isOpen && store.Open(file, pages::PageFieldKind::Height).empty() && store.Layout().Header.Key == 1 &&
               CountFiles() == 1,
           "an abandoned patch whose store the browser loses gives the old store at the next open");
}

} // namespace

int main()
{
    FaultyStorage& storage = FaultyStorage::Mount(kRoot.c_str());
    for (const auto check :
         {CheckACopyIntoAFullStorage, CheckACopyOfAFileThatStopsARead, CheckACopyOfAFileThatIsReplaced,
          CheckACopyOfAFileThatGetsShorter, CheckACopyOverAnOldFile, CheckAFolderIntoAFullStorage,
          CheckAFolderIntoItself, CheckWholeCopies, CheckSavesInASmallStorage, CheckARefusedMove, CheckAMoveHalfDone,
          CheckAMoveHalfDoneDuringARead, CheckALostFileComesBack, CheckTheLaterOfTwoLostSavesComesBack,
          CheckALostFileIsNotAbsent, CheckACopyOfALostFile, CheckACopyOfAFolderWithALostFile,
          CheckTheFactsOfALostFile, CheckARestorePointOfALostFile, CheckAGameSaveThatTheBrowserLoses,
          CheckAReadDuringASaveThatTheBrowserLoses, CheckALostFileInAFullStorage, CheckAMoveFromAnotherStorage,
          CheckTheRefusalsOfTheRename, CheckAReadDuringAPublication, CheckAReadDuringTwoPublications,
          CheckAnOpenOfAPageStoreDuringASave, CheckAPageStoreThatTheBrowserLoses,
          CheckAnAbandonedPatchThatTheBrowserLoses})
    {
        check(storage);
        storage.SetCapacity(FaultyStorage::kUnlimited);
        storage.SetReadableBytes(FaultyStorage::kUnlimited);
        storage.SetRefusesMoves(false);
        storage.SetMovesHalfDone(0);
        storage.SetReadsOnInTheNewFile(false);
        const std::vector<fs::directory_entry> left(fs::directory_iterator(kRoot), fs::directory_iterator{});
        for (const fs::directory_entry& entry : left)
            fs::remove_all(entry.path());
    }
    return s_Failures == 0 ? 0 : 1;
}
