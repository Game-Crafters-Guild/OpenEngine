// What the import of a picked folder leaves in the browser's storage, under node:
//
//   node build/<preset>/bin/FolderImportSmoke.js
//
// The page's folder picker and its storage are stand-ins in memory. Prints one PASS or FAIL line for each behavior and
// exits non-zero after a FAIL.
#include "Platform/Shell.h"

#include <emscripten/em_js.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

// The storage and the picked folder, as trees of { name: text or tree }, behind the calls of the File System Access API
// that the import makes. A name with null is a file that the browser cannot read. `room` is the number of characters
// that the storage still takes.
EM_JS(void, InstallPageStandIns, (), {
    const page = { storage: {}, pickedName: "", picked: null, room: Infinity, openWriters: 0, isDone: false };
    globalThis.folderImportPage = page;
    const refuse = (name, message) => { throw Object.assign(new Error(message), { name }); };
    const fileHandle = (tree, name) => ({
        kind: "file",
        name,
        getFile: async () =>
            tree[name] === null ? refuse("NotReadableError", "The file cannot be read.") : new Blob([tree[name]]),
        createWritable: async () => {
            let text = "";
            ++page.openWriters;
            return new WritableStream({
                write(bytes) {
                    if (bytes.length > page.room) {
                        --page.openWriters;
                        refuse("QuotaExceededError", "The storage is full.");
                    }
                    page.room -= bytes.length;
                    text += new TextDecoder().decode(bytes);
                },
                close() {
                    --page.openWriters;
                    tree[name] = text;
                },
                abort() { --page.openWriters; },
            });
        },
    });
    const folderHandle = (tree, name) => ({
        kind: "directory",
        name,
        async *keys() { yield* Object.keys(tree); },
        async *entries() {
            for (const key of Object.keys(tree))
                yield [key, tree[key] === null || typeof tree[key] === "string" ? fileHandle(tree, key)
                                                                                : folderHandle(tree[key], key)];
        },
        getFileHandle: async (key, options) => {
            if (!(key in tree) && options && options.create) tree[key] = "";
            return fileHandle(tree, key);
        },
        getDirectoryHandle: async (key, options) => {
            if (!(key in tree) && options && options.create) tree[key] = {};
            return folderHandle(tree[key], key);
        },
        removeEntry: async (key, options) => {
            if (!(key in tree)) refuse("NotFoundError", "The entry was not found.");
            if (page.openWriters > 0) refuse("NoModificationAllowedError", "A file of the entry is open.");
            if (typeof tree[key] === "object" && Object.keys(tree[key]).length > 0 && !(options && options.recursive))
                refuse("InvalidModificationError", "The folder has entries.");
            delete tree[key];
        },
    });
    // Node ends with the code 0 when a wait of main never ends.
    process.on("beforeExit", () => {
        if (!page.isDone) process.exit(1);
    });
    Object.defineProperty(globalThis.navigator, "storage",
                          { value: { getDirectory: async () => folderHandle(page.storage, "") } });
    globalThis.showDirectoryPicker = async () =>
        page.picked ? folderHandle(page.picked, page.pickedName) : refuse("AbortError", "The user closed the picker.");
});

EM_JS(void, SetDone, (), { globalThis.folderImportPage.isDone = true; });

// The next pick answers with the folder `name` that holds the JSON tree `files`; an empty text closes the picker.
EM_JS(void, SetPickedFolder, (const char* name, const char* files), {
    globalThis.folderImportPage.pickedName = UTF8ToString(name);
    globalThis.folderImportPage.picked = JSON.parse(UTF8ToString(files) || "null");
});

EM_JS(void, SetStorage, (const char* files, int room), {
    globalThis.folderImportPage.storage = JSON.parse(UTF8ToString(files));
    globalThis.folderImportPage.room = room;
    globalThis.folderImportPage.openWriters = 0;
});

EM_JS(char*, CopyStorageText, (), { return stringToNewUTF8(JSON.stringify(globalThis.folderImportPage.storage)); });

namespace
{

using GameEngine::Platform::FolderPurpose;
using GameEngine::Platform::SelectFolder;

constexpr const char kEmpty[] = "{}";
// A project that the user edited in the browser, a file with the next name, and the project's folder on the user's disk.
constexpr const char kEdited[] =
    R"json({"Game":{"Assets":{"level.scene":"edited"},"Game.json":"mine"},"Game (1)":"file"})json";
constexpr const char kOnDisk[] = R"({"Assets":{"level.scene":"disk"},"Empty":{},"Game.json":"disk"})";
// The browser does not give the second file.
constexpr const char kUnreadable[] = R"({"Assets":{"level.scene":"disk"},"Game.json":null})";
constexpr int kEnoughRoom = 1000;
// Room for the first file of kOnDisk and not for the second one.
constexpr int kRoomForOneFile = 6;

int s_Failures = 0;

void Report(bool isRight, const char* what)
{
    std::printf("%s: %s\n", isRight ? "PASS" : "FAIL", what);
    std::fflush(stdout);
    s_Failures += isRight ? 0 : 1;
}

std::string Storage()
{
    char* text = CopyStorageText();
    const std::string storage = text;
    std::free(text);
    return storage;
}

// The storage `tree` with one more folder at its end.
std::string WithFolder(const std::string& tree, const std::string& name, const std::string& files)
{
    return tree.substr(0, tree.size() - 1) + ",\"" + name + "\":" + files + "}";
}

void CheckAnImportIntoFreeStorage()
{
    SetStorage(kEmpty, kEnoughRoom);
    SetPickedFolder("Game", kOnDisk);
    const std::filesystem::path imported = SelectFolder(FolderPurpose::Contents);
    Report(imported == "/project/Game" && Storage() == R"({"Game":)" + std::string(kOnDisk) + "}",
           "a picked folder is copied into the storage under its own name");
}

void CheckAnImportBesideAProjectOfTheSameName()
{
    SetStorage(kEdited, kEnoughRoom);
    SetPickedFolder("Game", kOnDisk);
    const std::filesystem::path first = SelectFolder(FolderPurpose::Contents);
    const std::filesystem::path second = SelectFolder(FolderPurpose::Contents);
    const std::string expected = WithFolder(WithFolder(kEdited, "Game (2)", kOnDisk), "Game (3)", kOnDisk);
    Report(first == "/project/Game (2)" && second == "/project/Game (3)" && Storage() == expected,
           "an import gets a free name beside a project that has the name of the picked folder");
}

void CheckAnImportThatAFullStorageStops()
{
    SetStorage(kEdited, kRoomForOneFile);
    SetPickedFolder("Game", kOnDisk);
    std::string failure;
    const std::filesystem::path imported = SelectFolder(FolderPurpose::Contents, {}, &failure);
    Report(imported.empty() && Storage() == kEdited,
           "an import that a full storage stops leaves the storage as it was");
    Report(failure.ends_with("Reason: The storage is full."), "and the caller gets the reason");
}

void CheckAnImportOfAFileThatCannotBeRead()
{
    SetStorage(kEdited, kEnoughRoom);
    SetPickedFolder("Game", kUnreadable);
    const std::filesystem::path imported = SelectFolder(FolderPurpose::Contents);
    Report(imported.empty() && Storage() == kEdited,
           "an import that stops at a file it cannot read leaves the storage as it was");
}

void CheckAClosedPicker()
{
    SetStorage(kEdited, kEnoughRoom);
    SetPickedFolder("Game", "");
    std::string failure;
    Report(SelectFolder(FolderPurpose::Contents, {}, &failure).empty() && failure.empty() && Storage() == kEdited,
           "a closed picker imports nothing and is no failure");
}

// A user who chooses where to write picked the whole folder of the disk as a copy, for example Documents.
void CheckAFolderToWriteInto()
{
    SetStorage(kEdited, kEnoughRoom);
    SetPickedFolder("Game", kOnDisk);
    Report(GameEngine::Platform::SupportsFolderPicker(FolderPurpose::Contents) &&
               !GameEngine::Platform::SupportsFolderPicker(FolderPurpose::Location),
           "a page can copy a folder, and says that it cannot name a place on the disk");
    Report(SelectFolder(FolderPurpose::Location).empty() && Storage() == kEdited,
           "a pick of a folder to write into copies nothing");
}

} // namespace

int main()
{
    InstallPageStandIns();
    CheckAnImportIntoFreeStorage();
    CheckAnImportBesideAProjectOfTheSameName();
    CheckAnImportThatAFullStorageStops();
    CheckAnImportOfAFileThatCannotBeRead();
    CheckAClosedPicker();
    CheckAFolderToWriteInto();
    SetDone();
    // ASYNCIFY drops the value that main returns after its first wait.
    std::exit(s_Failures == 0 ? 0 : 1);
}
