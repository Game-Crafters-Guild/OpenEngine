#include "UndoRedo/UndoTrash/UndoTrashSweep.h"

#include "JobSystem/JobChannel.h"
#include "Logger/Logger.h"
#include "Platform/WebPersistentStorage.h"
#include "UndoRedo/UndoTrash/UndoTrash.h"

#include <emscripten/em_js.h>
#include <emscripten/emscripten.h>

#include <string>

// The browser calls this at the end of a sweep that left folders of steps: `kept` need their copies, and `failed` were
// not removed.
extern "C" EMSCRIPTEN_KEEPALIVE void GeWebReportUndoTrash(int kept, int failed)
{
    using ::Logger::Log;
    if (kept > 0)
        Log::Warning("Undo: '.Editor/UndoTrash' of the project has {} {} of copies that an earlier session needed when "
                     "it ended. They can be the only copies of those files, so the editor keeps them.",
                     kept, kept == 1 ? "folder" : "folders");
    if (failed > 0)
        Log::Warning("Undo: {} old {} in '.Editor/UndoTrash' of the project {} not removed. The console of the browser "
                     "has the reasons. The next open of the project tries again.",
                     failed, failed == 1 ? "folder" : "folders", failed == 1 ? "was" : "were");
}

// The whole sweep runs in the browser: nothing here waits for its answers. `undoTrash` is a path in the origin's
// storage. A page that is closed or reloaded runs no destructor, so its steps always leave their copies.
// clang-format off
EM_JS(void, GeWebSweepUndoTrash,
      (const char* undoTrash, const char* lockExtension, const char* leftFile, const char* neededFile), {
    const parts = UTF8ToString(undoTrash).split('/');
    const extension = UTF8ToString(lockExtension);
    const left = UTF8ToString(leftFile);
    const needed = UTF8ToString(neededFile);
    const locks = globalThis.navigator && globalThis.navigator.locks;
    if (!locks) return; // no session can say that it lives; the request for this session's lock has told the Log
    const foldersIn = async (folder) => {
        const found = [];
        for await (const [name, entry] of folder.entries())
            if (entry.kind === 'directory') found.push([name, entry]);
        return found;
    };
    const sweep = async () => {
        let folder = await navigator.storage.getDirectory();
        for (const part of parts) folder = await folder.getDirectoryHandle(part);
        let kept = 0;
        let failed = 0;
        for (const [session, sessionFolder] of await foldersIn(folder))
            await locks.request(session + extension, { ifAvailable: true }, async (lock) => {
                if (!lock) return; // the page of the session is open
                for (const [step, stepFolder] of await foldersIn(sessionFolder)) {
                    // The rule of UndoTrash::IsLeftForSweep: a folder whose files cannot be read counts as needed.
                    const isLeft = await stepFolder.getFileHandle(left).then(() => true, () => false);
                    const isNeeded = await stepFolder.getFileHandle(needed)
                        .then(() => true, (e) => !e || e.name !== 'NotFoundError');
                    if (!isLeft || isNeeded) ++kept;
                    else await sessionFolder.removeEntry(step, { recursive: true }).catch((e) => {
                        ++failed;
                        console.warn('[Undo] the old copy', [session, step].join('/'), 'was not removed:', e);
                    });
                }
                await folder.removeEntry(session).catch(() => {}); // fails while something is in it
            });
        if (kept + failed > 0) _GeWebReportUndoTrash(kept, failed);
    };
    sweep().catch((e) => {
        if (!e || e.name !== 'NotFoundError') // no step of this project kept a copy yet
            console.warn('[Undo] the old copies in', parts.join('/'), 'were not all removed:', e);
    });
});
// clang-format on

namespace GameEngine::Editor
{

UndoTrashSweep::UndoTrashSweep(::JobSystem::WorkStealingThreadPool& /*jobSystem*/) {}

UndoTrashSweep::~UndoTrashSweep() = default;

void UndoTrashSweep::OpenProject(const std::filesystem::path& projectRoot)
{
    // First, because the browser answers in order: the sweep never gets the lock of this session.
    UndoTrash::StartSession(projectRoot);

    const std::string undoTrash = Platform::Web::NameInPersistentStorage(UndoTrash::FolderIn(projectRoot));
    if (!undoTrash.empty()) // a project outside the storage goes with the page
        GeWebSweepUndoTrash(undoTrash.c_str(), UndoTrash::kLockExtension, UndoTrash::kLeftForSweepFile,
                            UndoTrash::kNeededFile);
}

} // namespace GameEngine::Editor
