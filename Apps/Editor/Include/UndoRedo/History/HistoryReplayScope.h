#pragma once

#include "AssetCore/AssetFileContent.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::Editor
{
/// A document that holds another text than the one that the replay of a step expects, or that is gone, because it took a
/// change from outside the history: a pull, or another program.
struct ChangedSinceStep
{
    std::filesystem::path File;
    AssetFileContent Content; // its text now, which the replay would take away; kMissingAssetFile for none
    bool IsDeleted = false;   // by the replay, which puts no other text there
    std::string Name;         // of File for the user, from GetStoppingChanges

    /// The same content of the same file. Another file with the same name is another change.
    bool operator==(const ChangedSinceStep& other) const;
};

/// What a replay may take away. The default is nothing.
struct ReplayConsent
{
    /// The user saw these changes and chose to lose them. A newer change of the same document is not one of them.
    std::vector<ChangedSinceStep> Changes;
    /// A caller without a screen asked to lose each change.
    bool TakesEachChange = false;
};

/// The replay of a step that puts a whole text into a document.
struct TextReplay
{
    const void* Step = nullptr;                // names the step: the same in its undo and in its redo
    std::filesystem::path File;                // of the document; it needs no file there
    std::optional<std::string_view> Current;   // the text that the document holds; none when it is gone
    std::optional<std::string_view> Expected;  // the text that the step left there, or found there; none for no document
    std::string_view Shown;                    // the text that the replay puts there
};

/// What the step does with its document.
enum class TextReplayAnswer
{
    Write,   // it writes Shown, and keeps Current for the way back
    Nothing, // the document needs no write: the step is Written, and keeps the texts that it has
    Refuse,  // the step is Refused, and the user hears the name of the document
};

/// One replay of undo history. Observers may refresh during it, but must not author additional changes. Main thread only.
class HistoryReplayScope
{
public:
    explicit HistoryReplayScope(ReplayConsent consent);
    ~HistoryReplayScope();
    HistoryReplayScope(const HistoryReplayScope&) = delete;
    HistoryReplayScope& operator=(const HistoryReplayScope&) = delete;
    static bool IsActive();

    /// A step asks this before it changes its document. Write when the document holds Expected, also when Shown is the same
    /// text: a step can hold more than the text, such as a selection. Nothing when it holds Shown and not Expected, and again
    /// when the same replay takes that step back, because a later one was refused. Refuse when it holds neither, and the
    /// consent does not have that change. A difference in the line ends is no change.
    static TextReplayAnswer Ask(const TextReplay& replay);
    /// The question for a step that takes the whole document away and knows only its content. The step asks it when the
    /// document holds another content than the step left there. False when the consent does not have `change`: the step
    /// is Refused then, and the user hears the name of the document.
    static bool MayTakeAway(ChangedSinceStep change);
    /// A step that is Refused for a cause that the user must remove first says it here: `reason` is what happened and the
    /// fix, in whole sentences. The user hears the first reason of a replay, and gets no choice to go on anyway.
    static void ExplainRefusal(std::string reason);

    /// Each change that Ask or MayTakeAway refused. Empty when another cause stopped the replay. Its Name is the file
    /// name, and the folders above it as far as another changed file of the replay has the same name, also one that the
    /// user gave up.
    std::vector<ChangedSinceStep> GetStoppingChanges() const;
    /// The reason that a step gave to ExplainRefusal. Empty for none.
    const std::string& GetReason() const { return m_Reason; }

private:
    HistoryReplayScope* m_Outer;
    ReplayConsent m_Consent;
    std::vector<const void*> m_StepsWithoutWrite; // the steps that Ask gave Nothing, and that are not taken back
    std::vector<ChangedSinceStep> m_StoppingChanges;
    std::string m_Reason;
};
} // namespace GameEngine::Editor
