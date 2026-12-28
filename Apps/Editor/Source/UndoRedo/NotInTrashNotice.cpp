#include "UndoRedo/NotInTrashNotice.h"

#include "Assets/AssetPathKey.h"
#include "Platform/Trash.h"
#include "SceneView/SceneViewNoticeOverlay.h"
#include "Types/PathUtils.h"
#include "Types/Types.h"
#include "UndoRedo/UndoRedoService.h"

#include <algorithm>
#include <cstddef>
#include <format>
#include <string>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
constexpr std::size_t kNamedFiles = 3;

// Who has the files of a delete.
enum class Holder : uint8
{
    Undo,
    Copies, // that a refused undo left in the project
    Nobody,
};

struct Delete
{
    const IEditorCommand* Step = nullptr; // null when it left the history
    std::vector<std::filesystem::path> Files;
    Holder FilesAreWith = Holder::Undo;
};

// What the notice shows. Empty while it is closed.
struct Shown
{
    std::vector<Delete> Deletes;
    UndoRedoService* History = nullptr;
};

Shown& GetShown()
{
    static Shown s_Shown;
    return s_Shown;
}

bool IsNewestStepShown()
{
    const Shown& shown = GetShown();
    return shown.History && std::ranges::any_of(shown.Deletes, [&shown](const Delete& entry)
                                                { return entry.Step && shown.History->IsNewestStep(*entry.Step); });
}

// The dialog can keep its button while the user does another step.
void UndoNewest()
{
    if (IsNewestStepShown())
        GetShown().History->Undo();
}

void Close()
{
    GetShown().Deletes.clear();
    ClearSceneViewStandingNotice(SceneViewStandingNoticeKind::NotInTrash);
}

// The names of the files that `holder` has, and how many there are.
std::pair<std::string, std::size_t> NameFiles(Holder holder)
{
    std::vector<std::string> named;
    std::size_t count = 0;
    for (const Delete& entry : GetShown().Deletes)
        for (const std::filesystem::path& file : entry.Files)
            if (entry.FilesAreWith == holder && ++count <= kNamedFiles)
                named.push_back(PathToUtf8(file.filename()));
    return {ListFileNames(named, count), count};
}

std::string Describe()
{
    std::string text;
    if (const auto [names, count] = NameFiles(Holder::Undo); count > 0)
        text = std::format("Deleted, but not in {}: {}. Undo brings {} back until the delete leaves the Undo History, "
                           "for example when you open another scene.",
                           Platform::kTrashName, names, count == 1 ? "it" : "them");
    if (const auto [names, count] = NameFiles(Holder::Copies); count > 0)
        text += std::format("{}Undo could not bring back {}. The project keeps the {}, and the Log has the folder.",
                            text.empty() ? "" : " ", names, count == 1 ? "copy" : "copies");
    if (const auto [names, count] = NameFiles(Holder::Nobody); count > 0)
        text += std::format("{}Deleted for good: {}. Neither {} nor Undo has {}.", text.empty() ? "" : " ", names,
                            Platform::kTrashName, count == 1 ? "it" : "them");
    return text;
}

// `dialogTitle` is empty for a change of a notice that the user has seen.
void Show(std::string dialogTitle)
{
    const Shown& shown = GetShown();
    if (shown.Deletes.empty())
        return Close();
    SceneViewNoticeAction undo;
    if (shown.History)
        undo = {"Undo", "Undoes the last step, which deleted them.", &UndoNewest, &IsNewestStepShown};
    ShowSceneViewStandingNotice(SceneViewStandingNoticeKind::NotInTrash, Describe(), std::move(undo),
                                {"Close", "Hides this notice.", &Close}, std::move(dialogTitle));
}

// For a notice with new files.
std::string DialogTitle()
{
    return std::format("Not in {}", Platform::kTrashName);
}

std::vector<Delete>::iterator Find(const IEditorCommand& step)
{
    return std::ranges::find(GetShown().Deletes, &step, &Delete::Step);
}
} // namespace

void NotInTrashNotice::Add(const IEditorCommand& step, std::vector<std::filesystem::path> files,
                           UndoRedoService* history)
{
    Shown& shown = GetShown();
    if (const auto known = Find(step); known != shown.Deletes.end())
        shown.Deletes.erase(known);
    shown.Deletes.push_back({&step, std::move(files)});
    shown.History = history;
    Show(DialogTitle());
}

void NotInTrashNotice::AddGoneForGood(std::vector<std::filesystem::path> files)
{
    GetShown().Deletes.push_back({.Files = std::move(files), .FilesAreWith = Holder::Nobody});
    Show(DialogTitle());
}

void NotInTrashNotice::Remove(const IEditorCommand& step)
{
    if (const auto known = Find(step); known != GetShown().Deletes.end())
    {
        GetShown().Deletes.erase(known);
        Show({});
    }
}

void NotInTrashNotice::OnStepGone(const IEditorCommand& step, bool keepsCopies)
{
    if (const auto known = Find(step); known != GetShown().Deletes.end())
    {
        known->Step = nullptr; // before Show, which can throw: `step` is gone after this call
        known->FilesAreWith = keepsCopies ? Holder::Copies : Holder::Nobody;
        Show({});
    }
}

} // namespace GameEngine::Editor
