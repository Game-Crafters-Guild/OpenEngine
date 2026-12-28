#include "Scene/SceneTextDifference.h"

#include "SceneDoc.h"
#include "SceneSectionHeader.h"

#include <cstddef>

namespace GameEngine::Scene
{
namespace
{

// The lines of a scene text that say something about its objects, one after the other.
class ObjectLines
{
public:
    explicit ObjectLines(std::string_view text) : m_Rest(text) { Advance(); }

    // Empty at the end of the text.
    std::string_view GetLine() const { return m_Line; }
    std::string_view GetSection() const { return m_Section; }

    void Advance()
    {
        m_Line = {};
        while (m_Line.empty() && !m_Rest.empty())
        {
            const std::size_t end = m_Rest.find('\n');
            const std::string_view line = TrimLineSpace(m_Rest.substr(0, end));
            m_Rest = end == std::string_view::npos ? std::string_view{} : m_Rest.substr(end + 1);
            if (line.empty())
                continue;
            if (IsSectionHeaderLine(line))
            {
                m_Section = line;
                m_IsEditorState = line == "[hierarchy_ui]" || line == "[editor_camera]";
                if (line.starts_with("[scene ")) // it has the name of the file
                    continue;
            }
            // The comments at the end of a file stand below the sections of the editor.
            if (!m_IsEditorState || line.front() == ';')
                m_Line = line;
        }
    }

private:
    std::string_view m_Rest;
    std::string_view m_Line;
    std::string_view m_Section;
    bool m_IsEditorState = false;
};

} // namespace

std::optional<SceneTextDifference> FindUnsavedChange(ECS::World& world, const std::filesystem::path& sceneFilePath,
                                                     std::string_view fileText, const KeptSceneLines& kept,
                                                     const SceneWriteOptions& options)
{
    std::string saved;
    if (const SceneIOResult made =
            MakeSceneFileText(world, sceneFilePath, kept, options, SceneTextUse::Comparison, saved);
        !made)
        return SceneTextDifference{.NoSave = made.Error->message};

    ObjectLines inFile(fileText);
    ObjectLines inSave(saved);
    while (!inFile.GetLine().empty() && inFile.GetLine() == inSave.GetLine())
    {
        inFile.Advance();
        inSave.Advance();
    }
    if (inFile.GetLine() == inSave.GetLine())
        return std::nullopt;
    const std::string_view section = inSave.GetLine().empty() ? inFile.GetSection() : inSave.GetSection();
    return SceneTextDifference{.Section = std::string(section),
                               .LineInFile = std::string(inFile.GetLine()),
                               .LineInSave = std::string(inSave.GetLine())};
}

} // namespace GameEngine::Scene
