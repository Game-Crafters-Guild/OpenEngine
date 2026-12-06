#pragma once

#include "UI/Controls/InspectorNotice.h"

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

namespace GameEngine::Editor
{

/// The warning line for values a material file holds and its shader does not use, names in the code
/// font, with Remove Unused Values and Copy Shader Lines. Names that do not fit in kMaxLines rows end
/// in "and N more"; the line's tooltip gives each value and the file to declare it in.
class UnusedValuesNotice final : public EditorUI::InspectorNotice
{
public:
    /// The most rows the line takes while it shows more than one name; one name always shows.
    static constexpr int kMaxLines = 3;

    /// What the line names and what its buttons act on.
    struct Content
    {
        /// The unused keys, in the order the line names them.
        std::vector<std::string> Names;
        /// For each name, the value the shader uses and the file's value.
        std::vector<std::string> ValueSentences;
        /// The lines that make the shader use the values, which Copy Shader Lines copies.
        std::string ShaderLines;
        /// The surface file the lines go in.
        std::string ShaderFile;
        /// The material file Remove Unused Values edits.
        std::string MaterialFile;
    };

    /// Remove Unused Values calls `onRemove`.
    UnusedValuesNotice(Content content, std::function<void()> onRemove);

    /// Fits the names to kMaxLines lines at the line's width, one name less per layout.
    void OnPostLayout() override;

private:
    void ShowLine();
    void RequestShowLine();
    // Stacks the two buttons at the plate's width when they do not fit one row beside each other.
    void FitButtons();
    int CountLineRows() const;
    void CopyShaderLines();
    void ShowCopyLabel();

    Content m_Content;
    // The names the line shows; the rest are counted as "N more".
    size_t m_Shown = 0;
    // The line's width at the last fit; negative before the first.
    float m_FitWidth = -1.0f;
    // A fit step waits for the next update to show its text.
    bool m_ShowPending = false;
    // The two buttons' widths side by side at their content width, and whether they are stacked.
    float m_ButtonsWidth = 0.0f;
    bool m_Stacked = false;
};

} // namespace GameEngine::Editor
