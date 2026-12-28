#pragma once

#include <functional>
#include <memory>
#include <filesystem>
#include <vector>
#include <string>
#include "Assets/DocumentFile.h"
#include "UI/Controls/DockPanel.h"
#include "UI/PeriodicRefreshHandle.h"
#include "Events/Event.h"
#include "UnsavedDocuments/UnsavedDocumentOwner.h"

namespace GameEngine {

class TextArea;
class ScriptTextArea;
class ScrollView;
class Button;
class Dropdown;
class Label;
class TextField;
class CompletionPopup;
namespace Editor { class UndoRedoService; class ScriptHistoryDocument; }

/**
 * @brief Represents a variable/field extracted from a C# script.
 */
struct ScriptVariable {
    std::string Name;           // Variable name
    std::string TypeName;       // Type name (int, float, string, Vector3, etc.)
    std::string Value;          // Current value as string
    bool IsPublic = false;      // Is it a public field?
    bool HasSerializeField = false; // Has [SerializeField] attribute?
    size_t LineNumber = 0;      // Line number in source (1-based)
    size_t StartPos = 0;        // Start position in source
    size_t EndPos = 0;          // End position in source (for value replacement)
};

/**
 * @brief Represents a method/function found in a C# script, used for the members outline.
 */
struct ScriptMethod {
    std::string Name;       // Method name
    size_t LineNumber = 0;  // Line number in source (1-based)
};

/**
 * @brief Editor panel for editing C# scripts with syntax highlighting support.
 * 
 * ScriptEditorPanel provides a dockable panel that allows editing script files
 * directly in the editor. It supports:
 * - Multi-line code editing with TextArea
 * - Save functionality
 * - File path tracking
 * - Unsaved changes detection
 */
class ScriptEditorPanel : public DockPanel, public Editor::UnsavedDocumentOwner {
public:
    std::string_view DeclaredTabIconClass() const override { return "script-icon"; }

    ScriptEditorPanel();
    ~ScriptEditorPanel() override;

    // "Script Editor / Save" catalog shortcut. Handled only while focus is
    // inside the panel: the key is also offered to a merely-hovered panel, and
    // consuming it there would swallow the app's Save Scene binding.
    void OnEvent(UIEvent& e) override;
    void OnOwnerManagerChanged(UIManager* owner) override;

    /**
     * @brief Open a script file for editing.
     * @param scriptPath Path to the .cs script file
     * @return true if the file was successfully opened
     */
    bool OpenScript(const std::filesystem::path& scriptPath);

    /**
     * @brief Save the current script to disk.
     * @return true if the file was successfully saved
     */
    bool SaveScript();

    // The opened scripts with unsaved text, also those that the panel does not show. The save shows a script whose file
    // changed on disk with the question about it. The discard puts each script back to the text of its file.
    std::vector<std::string> UnsavedDocumentNames() const override;
    void SaveUnsavedDocuments(UIElement* questionRoot, Editor::DocumentsSaved onDone) override;
    void DiscardUnsavedDocuments() override;

    /**
     * @brief Get the currently open script path.
     * @return Path to the current script, or empty if none is open
     */
    std::filesystem::path GetCurrentScriptPath() const;

    /**
     * @brief Set callback for when a C# script has been written to disk.
     *
     * Only C# saves fire it: a saved shader reaches the material pipeline through
     * the file watcher and needs nothing from the app.
     */
    void SetOnCSharpScriptSaved(std::function<void(const std::filesystem::path&)> cb) {
        m_OnCSharpScriptSaved = std::move(cb);
    }

    /**
     * @brief Set callback for when a C# script is opened (for Inspector integration).
     *
     * Only C# opens fire it: the payload is the parsed serializable fields, and
     * a shader has none — announcing an empty list for one puts the C# "no
     * serializable fields" hint on a .glsl.
     *
     * @param cb Callback receiving the script path and parsed variables
     */
    void SetOnCSharpScriptOpened(std::function<void(const std::filesystem::path&, const std::vector<ScriptVariable>&)> cb) {
        m_OnCSharpScriptOpened = std::move(cb);
    }

    /**
     * @brief Set callback for when script variables change (text edited).
     */
    void SetOnScriptVariablesChanged(std::function<void(const std::vector<ScriptVariable>&)> cb) {
        m_OnScriptVariablesChanged = std::move(cb);
    }

    /**
     * @brief Set callback for when the script's method list changes.
     * @param cb Callback receiving the updated list of methods
     */
    void SetOnScriptMembersChanged(std::function<void(const std::vector<ScriptMethod>&)> cb) {
        m_OnScriptMembersChanged = std::move(cb);
    }
    
    /**
     * @brief Set callback when caret or selection moves in the script (to sync the Inspector).
     * @param cb Variable name if overlapping a serialized value, or empty if not.
     *           Second arg is true when there is a non-empty selection in that value (inspector should focus the field).
     */
    void SetOnCaretPositionChanged(std::function<void(const std::string& varName, bool focusInspectorField)> cb) {
        m_OnCaretPositionChanged = std::move(cb);
    }

    /**
     * @brief Get the currently parsed script variables.
     */
    const std::vector<ScriptVariable>& GetScriptVariables() const { return m_ScriptVariables; }

    /**
     * @brief Get the currently scanned script methods (for the members outline).
     */
    const std::vector<ScriptMethod>& GetScriptMethods() const { return m_ScriptMethods; }

    /**
     * @brief Scroll the script editor to a specific line and move the caret there.
     * @param lineNumber 1-based line number
     */
    void ScrollToLine(size_t lineNumber, const std::string& highlightName = {}, size_t diagnosticColumn = 0);

    /**
     * @brief Update a variable's value in the script source.
     * @param varName Variable name to update
     * @param newValue New value as string
     * @return true if the variable was found and updated
     */
    bool UpdateVariableValue(const std::string& varName, const std::string& newValue);
    
    /**
     * @brief Highlight and scroll to a variable in the script editor.
     * @param varName Variable name to highlight
     */
    void HighlightVariable(const std::string& varName);
    
    /**
     * @brief Clear variable highlighting in the script editor.
     */
    void ClearVariableHighlight();

    /**
     * @brief Set the editor's undo/redo service for text edit history.
     */
    void SetUndoRedoService(Editor::UndoRedoService* undo) { m_UndoRedo = undo; }

private:
    void SetupUI();
    void OnTextChanged();
    void OnSaveButtonClicked();
    void UpdateTitle();
    // Puts `document` into the panel, with its text also when that is not saved.
    void ShowDocument(const std::shared_ptr<Editor::ScriptHistoryDocument>& document);
    // The text of `document`. The control holds it while the panel shows the script, so also a change that nobody
    // reported to the panel is asked about, saved, and kept when another script opens.
    const std::string& TextOf(const Editor::ScriptHistoryDocument& document) const;
    bool HasUnsavedText(const Editor::ScriptHistoryDocument& document) const;
    // ChangedOnDisk when the file has a text that nobody saw. The answer to AskAboutDiskChange lets a save replace it.
    // After Failed, `reason` is for the text about it (Editor::DescribeSourceAssetNotSaved).
    Editor::DocumentSave SaveDocument(const std::shared_ptr<Editor::ScriptHistoryDocument>& document,
                                      std::string& reason);
    // Saves the opened scripts from `next` on. A script that changed on disk waits for its answer when `asks` is true,
    // else its text goes into a new file.
    void SaveUnsavedScripts(size_t next, bool asks, std::vector<std::string> notInTheirFiles,
                            Editor::DocumentsSaved onDone);
    // Writes the text into a new file beside the script and shows the text of the script's file. Says where it is, or
    // why it is not written.
    static std::string MoveTextToANewFile(Editor::ScriptHistoryDocument& document);
    // The element whose window shows a question: the panel, or m_QuestionRoot when no window shows the panel.
    UIElement& QuestionAnchor();
    // Asks about the shown script, whose file changed on disk. `onReplace` runs when the next save may write over the
    // file. `onReload` gets true when the panel shows the text of the file, and false when the file does not read: the
    // panel then keeps its text.
    void AskAboutDiskChange(std::function<void()> onReplace, std::function<void(bool isReloaded)> onReload);
    // Drops the edits of the shown script and shows the text of its file. False when the file does not read.
    bool ReloadShownScript();
    void OnSearchTextChanged(const std::string& searchText);
    void FindAllMatches(const std::string& searchText);
    void NavigateToMatch(int index);
    void NavigateToNextMatch();
    void NavigateToPreviousMatch();
    void ApplyTextScalePercent(float percent, bool persist);
    void AdjustTextScaleFromScroll(float scrollY);
    float GetScriptFontSizePx() const;
    
    // Variable parsing
    void ParseScriptVariables();
    std::vector<ScriptVariable> ParseVariablesFromSource(const std::string& source);

    // Code completion
    void ShowCompletions();
    void HideCompletions();
    std::string GetWordPrefixAtCaret(size_t* outWordStart) const;
    std::vector<std::string> BuildSuggestions(const std::string& prefix) const;
    void ScanMethodNames(const std::string& source);
    void AcceptCompletion(const std::string& text);

    // Where the panel asks while no window shows it (SaveUnsavedDocuments).
    UIElement::WeakRef<UIElement> m_QuestionRoot;

    // UI elements (owned by UI tree via DockPanel::AddChild)
    ScrollView* m_ScrollView = nullptr;
    ScriptTextArea* m_TextArea = nullptr;
    Button* m_SaveButton = nullptr;
    Dropdown* m_TextScaleDropdown = nullptr;
    Label* m_UnsavedIndicator = nullptr; // Asterisk indicator for unsaved changes
    TextField* m_SearchField = nullptr;

    // State
    // C# gets Inspector variable parsing, the members outline and the saved
    // hook; every other language (GLSL, plain text) is edit-and-save only.
    bool m_IsCSharpScript = false;
    std::string m_LastSavedContent;
    std::string m_LastUndoContent; // For tracking undo states
    bool m_IsLoading = false;
    bool m_IsUndoRedoOperation = false;
    bool m_SyncingTextScaleDropdown = false;
    float m_TextScalePercent = 100.0f;
    
    // Search state
    std::vector<size_t> m_SearchMatches; // Byte positions of matches
    int m_CurrentMatchIndex = -1;
    std::string m_CurrentSearchText;

    // Undo/Redo service (not owned)
    void RefreshFromHistoryDocument();
    bool IsShownScriptUnsaved() const;
    std::shared_ptr<Editor::ScriptHistoryDocument> m_HistoryDocument;
    std::filesystem::path m_TitlePath; // of m_HistoryDocument when the title was made
    PeriodicRefreshHandle m_TitleRefresh;
    // Each script that was opened. It holds the unsaved text of a script that is not shown: the undo history holds a
    // document only as long as it has a step of it, and the open of a scene clears the history.
    std::vector<std::shared_ptr<Editor::ScriptHistoryDocument>> m_OpenedDocuments;
    EventSubscription m_HistoryDocumentSubscription;
    Editor::UndoRedoService* m_UndoRedo = nullptr;

    // Parsed script variables
    std::vector<ScriptVariable> m_ScriptVariables;

    // Completion state
    CompletionPopup* m_CompletionPopup = nullptr;
    size_t           m_CompletionWordStart = 0;
    std::vector<std::string> m_ScriptMethodNames;

    // Members outline (populated alongside m_ScriptMethodNames)
    std::vector<ScriptMethod> m_ScriptMethods;

    // Callbacks
    std::function<void()> m_CancelQuestion; // of the last AskAboutDiskChange
    std::function<void(const std::filesystem::path&)> m_OnCSharpScriptSaved;
    std::function<void(const std::filesystem::path&, const std::vector<ScriptVariable>&)> m_OnCSharpScriptOpened;
    std::function<void(const std::vector<ScriptVariable>&)> m_OnScriptVariablesChanged;
    std::function<void(const std::vector<ScriptMethod>&)> m_OnScriptMembersChanged;
    std::function<void(const std::string& varName, bool focusInspectorField)> m_OnCaretPositionChanged;
    
    // Helper to check if caret is in a variable value
    void CheckCaretPosition();
};

} // namespace GameEngine
