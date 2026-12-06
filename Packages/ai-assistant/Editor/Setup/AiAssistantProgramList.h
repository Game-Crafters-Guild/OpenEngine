#pragma once

#include "Providers/SetupStatus.h"
#include "UI/UIElement.h"

#include <functional>
#include <span>
#include <string>
#include <vector>

namespace GameEngine
{
class Button;
class Label;
class UIManager;

namespace EditorUI
{
class InspectorNotice;
}

/// Find it's result under the program path row (AiAssistantSetup/AiAssistantProgramList.uxml): a
/// line, then a row per candidate with its file name, its folder, its version, why it does not fit,
/// and Use, which is on only for a candidate that fits.
class AiAssistantProgramList final : public UIElement
{
public:
    /// `use` gets the path of the candidate whose Use the user clicked.
    explicit AiAssistantProgramList(std::function<void(const std::string& path)> use);

    /// Builds the list from its layout; false, with the cause in the log, when the layout is missing.
    bool Build(UIManager& ui);

    /// While Find it runs: the line says what is searched, and no row shows.
    void ShowSearching();
    /// One row per candidate, in order; none is empty. The row of `inUse`, the configured program,
    /// reads "In use" in the place of its Use. When no candidate fits, the line ends with `install`,
    /// where the program comes from.
    void ShowCandidates(std::span<const ProgramCandidate> candidates, const std::string& install,
                        const std::string& inUse);
    /// The configured program is now `inUse`: its row reads "In use", the others offer Use.
    void ShowInUse(const std::string& inUse);
    /// No row: `text`, what to do, in an error notice.
    void ShowNoneFound(const std::string& text);
    /// No row: `text` as the line, a note that needs no action.
    void ShowNote(const std::string& text);
    /// A row of the list shown last has Use on.
    bool HasUsable() const { return m_HasUsable; }

private:
    /// The parts of one row that follow the configured program.
    struct Row
    {
        std::string Path;
        bool Usable = false;
        Button* Use = nullptr;
        Label* InUse = nullptr;
    };

    void AddRow(UIManager& ui, const ProgramCandidate& candidate);

    std::function<void(const std::string& path)> m_Use;
    Label* m_Line = nullptr;
    EditorUI::InspectorNotice* m_NoneFound = nullptr;
    UIElement* m_Rows = nullptr;
    std::vector<Row> m_RowParts;
    std::string m_Install;
    bool m_HasUsable = false;
};
} // namespace GameEngine
