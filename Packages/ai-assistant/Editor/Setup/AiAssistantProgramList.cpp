#include "Setup/AiAssistantProgramList.h"

#include "FileSystem/FileSystem.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/InspectorNotice.h"
#include "UI/Controls/Label.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <string_view>
#include <utility>

namespace GameEngine
{
namespace
{
constexpr const char* kLayoutAssetPath =
    "ai-assistant:Editor/UI/controls/AiAssistantSetup/AiAssistantProgramList.uxml";
constexpr const char* kRowLayoutAssetPath =
    "ai-assistant:Editor/UI/controls/AiAssistantSetup/AiAssistantProgramRow.uxml";
constexpr const char* kStyleAssetPath = "Editor/UI/controls/AiAssistantSetup/AiAssistantProgramList.css";
constexpr const char* kPackageAlias = "ai-assistant";
// The framed list and its rows are the setup step list's (SetupStepList.css), one style for both.
constexpr const char* kFramedListStyleAssetPath = "UI/controls/SetupStepList/SetupStepList.css";
constexpr const char* kEditorAlias = "editor";
constexpr const char* kHiddenClass = "hidden";
constexpr const char* kTextClass = "ai-setup-program-text";
constexpr const char* kNameClass = "ai-setup-program-name";
constexpr const char* kFolderClass = "ai-setup-program-folder";
constexpr const char* kVersionClass = "ai-setup-program-version";
constexpr const char* kFixClass = "ai-setup-program-fix";
constexpr const char* kUseClass = "ai-setup-program-use";
constexpr const char* kInUseClass = "ai-setup-program-in-use";
constexpr const char* kDividedClass = "setup-step-row-divided";
constexpr const char* kRefusedNameClass = "ai-setup-program-name-refused";

void SetHidden(UIElement& element, bool hidden)
{
    if (hidden)
        element.AddClass(kHiddenClass);
    else
        element.RemoveClass(kHiddenClass);
}

// Shows `text` in `label`, or hides the label when there is none.
void ShowLine(Label& label, const std::string& text)
{
    label.SetText(text);
    SetHidden(label, text.empty());
}

// The path separators of this platform: Windows takes either kind.
#if defined(_WIN32)
constexpr std::string_view kSeparators = "/\\";
#else
constexpr std::string_view kSeparators = "/";
#endif

// The length of the folder part of `path`: everything before its last separator.
std::size_t FolderLength(std::string_view path)
{
    const std::size_t separator = path.find_last_of(kSeparators);
    return separator == std::string_view::npos ? 0 : separator;
}

// `a` and `b` name the same file: their places on disk, which have the letter case on disk, compare by the rule of
// a resolved path (kResolvedPathLetterCase).
bool SamePath(const std::string& a, const std::string& b)
{
    return FoldPathCase(FileSystem::PathAsOnDisk(PathFromUtf8(a)).lexically_normal(), kResolvedPathLetterCase) ==
           FoldPathCase(FileSystem::PathAsOnDisk(PathFromUtf8(b)).lexically_normal(), kResolvedPathLetterCase);
}
} // namespace

AiAssistantProgramList::AiAssistantProgramList(std::function<void(const std::string& path)> use)
    : m_Use(std::move(use))
{
    RequestSubtreeStyleAssetPath(kFramedListStyleAssetPath, kEditorAlias);
    RequestSubtreeStyleAssetPath(kStyleAssetPath, kPackageAlias);
}

bool AiAssistantProgramList::Build(UIManager& ui)
{
    if (!ui.InstantiateLayoutChildrenFromAssetPath(this, kLayoutAssetPath))
    {
        Logger::Log::Error("AI Assistant: {} did not instantiate; check that the package's assets are staged.",
                           kLayoutAssetPath);
        return false;
    }
    m_Line = dynamic_cast<Label*>(FindById("AiSetupProgramsLine"_sid));
    m_NoneFound = dynamic_cast<EditorUI::InspectorNotice*>(FindById("AiSetupProgramsNone"_sid));
    m_Rows = FindById("AiSetupProgramsRows"_sid);
    if (!m_Line || !m_NoneFound || !m_Rows)
    {
        Logger::Log::Error("AI Assistant: {} is missing one of its controls.", kLayoutAssetPath);
        RemoveAllChildren();
        m_Line = nullptr;
        m_NoneFound = nullptr;
        m_Rows = nullptr;
        return false;
    }
    return true;
}

void AiAssistantProgramList::ShowSearching()
{
    ShowNote("Looking on PATH and in the install folders...");
}

void AiAssistantProgramList::ShowCandidates(std::span<const ProgramCandidate> candidates, const std::string& install,
                                            const std::string& inUse)
{
    UIManager* ui = GetOwnerManager();
    if (!m_Rows || !ui)
        return;
    m_Rows->RemoveAllChildren();
    m_RowParts.clear();
    m_Install = install;
    SetHidden(*m_Rows, candidates.empty());
    SetHidden(*m_NoneFound, true);
    for (const ProgramCandidate& candidate : candidates)
        AddRow(*ui, candidate);
    ShowInUse(inUse);
}

// Shows or hides the parts in place: a click on Use runs inside the button's own event.
void AiAssistantProgramList::ShowInUse(const std::string& inUse)
{
    if (m_RowParts.empty())
        return;
    m_HasUsable = false;
    for (const Row& row : m_RowParts)
    {
        const bool used = row.Usable && SamePath(row.Path, inUse);
        SetHidden(*row.Use, used);
        SetHidden(*row.InUse, !used);
        m_HasUsable = m_HasUsable || (row.Usable && !used);
    }
    const bool anyUsable = std::ranges::any_of(m_RowParts, [](const Row& row) { return row.Usable; });
    // The only program to use is the one in use: the line has nothing to ask.
    std::string line;
    if (m_HasUsable)
        line = "Click Use beside the program to set the path and check it.";
    else if (!anyUsable)
        line = "None of these can run the AI Assistant. " + m_Install;
    ShowLine(*m_Line, line);
}

void AiAssistantProgramList::ShowNoneFound(const std::string& text)
{
    if (!m_Rows)
        return;
    m_Rows->RemoveAllChildren();
    m_RowParts.clear();
    SetHidden(*m_Rows, true);
    SetHidden(*m_Line, true);
    m_NoneFound->SetText(text);
    SetHidden(*m_NoneFound, false);
    m_HasUsable = false;
}

void AiAssistantProgramList::ShowNote(const std::string& text)
{
    if (!m_Rows)
        return;
    m_Rows->RemoveAllChildren();
    m_RowParts.clear();
    SetHidden(*m_Rows, true);
    SetHidden(*m_NoneFound, true);
    ShowLine(*m_Line, text);
    m_HasUsable = false;
}

void AiAssistantProgramList::AddRow(UIManager& ui, const ProgramCandidate& candidate)
{
    auto row = std::make_unique<UIElement>();
    if (!ui.InstantiateLayoutChildrenFromAssetPath(row.get(), kRowLayoutAssetPath))
        return;
    UIElement* text = InspectorDrag::FindChildByClass(row.get(), kTextClass);
    auto* name = dynamic_cast<Label*>(InspectorDrag::FindChildByClass(text, kNameClass));
    auto* folder = dynamic_cast<Label*>(InspectorDrag::FindChildByClass(text, kFolderClass));
    auto* version = dynamic_cast<Label*>(InspectorDrag::FindChildByClass(text, kVersionClass));
    auto* fix = dynamic_cast<Label*>(InspectorDrag::FindChildByClass(text, kFixClass));
    auto* use = dynamic_cast<Button*>(InspectorDrag::FindChildByClass(row.get(), kUseClass));
    auto* inUse = dynamic_cast<Label*>(InspectorDrag::FindChildByClass(row.get(), kInUseClass));
    if (!name || !folder || !version || !fix || !use || !inUse)
    {
        Logger::Log::Error("AI Assistant: {} needs a '{}' element with Labels '{}', '{}', '{}' and '{}', a "
                           "Button '{}' and a Label '{}'.",
                           kRowLayoutAssetPath, kTextClass, kNameClass, kFolderClass, kVersionClass, kFixClass,
                           kUseClass, kInUseClass);
        return;
    }
    if (!m_Rows->GetChildren().empty())
        row->AddClass(kDividedClass);
    const std::string_view path = candidate.Path;
    const std::size_t folderLength = FolderLength(path);
    ShowLine(*name, std::string(folderLength == 0 ? path : path.substr(folderLength + 1)));
    ShowLine(*folder, std::string(path.substr(0, folderLength)));
    ShowLine(*version, candidate.Version);
    ShowLine(*fix, candidate.Reason);
    if (candidate.Usable)
    {
        use->SetTooltip("Sets the executable field to this program and checks it.");
        use->SetOnClick([this, chosen = candidate.Path](UIEvent&) { m_Use(chosen); });
    }
    else
    {
        name->AddClass(kRefusedNameClass);
        use->SetEnabled(false);
    }
    m_RowParts.push_back({.Path = candidate.Path, .Usable = candidate.Usable, .Use = use, .InUse = inUse});
    m_Rows->AddChild(std::move(row));
}
} // namespace GameEngine
