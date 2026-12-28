// The web editor clears the undo copies of closed tabs from the browser's storage when a project opens, under node:
//
//   node build/<preset>/bin/UndoTrashSweepSmoke.js
//
// The locks are the Web Locks of node, which have the browser's interface. The storage is a copy of the browser's
// interface in memory. Prints one PASS or FAIL line for each behavior and exits non-zero after a FAIL.
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"
#include "UndoRedo/UndoTrash/UndoTrash.h"
#include "UndoRedo/UndoTrash/UndoTrashSweep.h"

#include <emscripten/emscripten.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>

// clang-format off
EM_JS(void, MakeStorage, (), {
    const failure = (name) => Object.assign(new Error(name), { name });
    class Folder {
        constructor() { this.kind = "directory"; this.items = new Map(); }
        async *entries() { yield* this.items.entries(); }
        async find(name, kind) {
            const item = this.items.get(name);
            if (!item) throw failure("NotFoundError");
            if (item.kind !== kind) throw failure("TypeMismatchError");
            return item;
        }
        getDirectoryHandle(name) { return this.find(name, "directory"); }
        getFileHandle(name) { return this.find(name, "file"); }
        async removeEntry(name, options) {
            const item = this.items.get(name);
            if (!item) throw failure("NotFoundError");
            if (name === "held") throw failure("NoModificationAllowedError");
            if (item.kind === "directory" && item.items.size > 0 && !(options && options.recursive))
                throw failure("InvalidModificationError");
            this.items.delete(name);
        }
    }
    const root = new Folder();
    globalThis.putFile = (path) => {
        const names = path.split("/");
        const file = names.pop();
        let folder = root;
        for (const name of names) {
            if (!folder.items.has(name)) folder.items.set(name, new Folder());
            folder = folder.items.get(name);
        }
        folder.items.set(file, { kind: "file" });
    };
    globalThis.isStored = (path) => {
        let item = root;
        for (const name of path.split("/")) item = item && item.items && item.items.get(name);
        return !!item;
    };
    Object.defineProperty(globalThis.navigator, "storage",
                          { value: { getDirectory: async () => root }, configurable: true });
});

EM_JS(void, PutFile, (const char* path), { globalThis.putFile(UTF8ToString(path)); });
EM_JS(bool, IsStored, (const char* path), { return globalThis.isStored(UTF8ToString(path)); });

// Another tab of the origin holds the lock `name` until EndOtherTab.
EM_JS(void, HoldLockInOtherTab, (const char* name), {
    globalThis.navigator.locks.request(UTF8ToString(name),
                                       () => new Promise((resolve) => { globalThis.endOtherTab = resolve; }));
});
EM_JS(void, EndOtherTab, (), { globalThis.endOtherTab(); });

EM_JS(void, RemoveWebLocks, (), {
    Object.defineProperty(globalThis.navigator, "locks", { value: undefined, configurable: true });
});
// clang-format on

namespace
{

namespace UndoTrash = GameEngine::Editor::UndoTrash;

constexpr const char* kProject = "/project/game";
const std::string kSessions = "game/.Editor/UndoTrash/";
constexpr int kAnswerMilliseconds = 50;

int s_Failures = 0;
std::string s_Log; // the lines that the sweep wrote into the Log

void Report(bool isRight, const char* what)
{
    std::printf("%s: %s\n", isRight ? "PASS" : "FAIL", what);
    std::fflush(stdout);
    s_Failures += isRight ? 0 : 1;
}

// A step of the session `session`, with the copy of one file.
void PutStep(const std::string& session, const std::string& step, bool isLeftForSweep)
{
    const std::string folder = kSessions + session + "/" + step + "/";
    PutFile((folder + "0_Rock.png").c_str());
    if (isLeftForSweep)
        PutFile((folder + UndoTrash::kLeftForSweepFile).c_str());
}

bool HasStep(const std::string& session, const std::string& step)
{
    return IsStored((kSessions + session + "/" + step + "/0_Rock.png").c_str());
}

// A step of this session can leave its folder for a sweep, which it does only while other tabs see that this tab lives.
bool CanLeaveForSweep()
{
    const std::filesystem::path step = UndoTrash::NewStepFolder(std::filesystem::path(kProject) / "Assets");
    const bool isMade = !UndoTrash::MakeStepFolder(step);
    UndoTrash::LeaveForSweep(step);
    return isMade && std::filesystem::exists(step / UndoTrash::kLeftForSweepFile);
}

} // namespace

int main()
{
    MakeStorage();
    ::Logger::Log::Initialize({}); // a line before this goes to no sink
    auto sink = std::make_unique<::Logger::CallbackSink>();
    sink->RegisterCallback([](const ::Logger::LogMessage& message) { s_Log.append(message.Message) += '\n'; });
    ::Logger::Log::AddSink(std::move(sink));
    ::JobSystem::WorkStealingThreadPool pool(0);
    GameEngine::Editor::UndoTrashSweep sweep(pool);

    PutStep("closed", "done", true);
    PutStep("mixed", "done", true);
    PutStep("mixed", "needed", false);
    PutStep("open", "done", true);
    HoldLockInOtherTab((std::string("open") + UndoTrash::kLockExtension).c_str());

    sweep.OpenProject(kProject);
    // The browser runs the sweep only when this thread waits.
    const std::string own = UndoTrash::NewStepFolder("/project/game/Assets").parent_path().filename().string();
    PutStep(own, "done", true);
    Report(!CanLeaveForSweep(), "a step is not left for the sweep before the browser answers");
    emscripten_sleep(kAnswerMilliseconds);
    Report(CanLeaveForSweep(), "a step is left for the sweep when the tab has its lock");

    Report(!IsStored((kSessions + "closed").c_str()), "the folder of a closed tab goes");
    Report(!HasStep("mixed", "done"), "a step that is left for the sweep goes");
    Report(HasStep("mixed", "needed"), "a step that needs its copy keeps it");
    Report(s_Log.find("has 1 folder of copies") != std::string::npos, "the Log names the copy that stays");
    Report(HasStep("open", "done"), "the copies of an open tab stay");
    Report(HasStep(own, "done"), "the copies of this tab stay");

    EndOtherTab();
    sweep.OpenProject(kProject);
    emscripten_sleep(kAnswerMilliseconds);
    Report(!IsStored((kSessions + "open").c_str()), "the folder of the other tab goes when that is closed");
    Report(!IsStored((kSessions + own).c_str()), "the folder of the session before goes when the project opens again");

    PutStep("closed", "held", true);
    PutStep("closed", "later", true);
    PutStep("next", "done", true);
    PutStep("refused", "both", true);
    PutFile((kSessions + "refused/both/" + UndoTrash::kNeededFile).c_str());
    sweep.OpenProject(kProject);
    emscripten_sleep(kAnswerMilliseconds);
    Report(!HasStep("closed", "later") && !IsStored((kSessions + "next").c_str()),
           "a copy that the browser does not remove does not stop the sweep");
    Report(HasStep("closed", "held") && s_Log.find("1 old folder in") != std::string::npos,
           "the Log says that a copy was not removed");
    Report(HasStep("refused", "both"), "a step that needs its copy keeps it also when it is left for the sweep");

    PutStep("closed", "done", true);
    RemoveWebLocks();
    sweep.OpenProject(kProject);
    emscripten_sleep(kAnswerMilliseconds);
    Report(HasStep("closed", "done"), "a browser without Web Locks removes nothing");
    // With ASYNCIFY, the value that main returns after a wait does not reach node.
    std::exit(s_Failures == 0 ? 0 : 1);
}
