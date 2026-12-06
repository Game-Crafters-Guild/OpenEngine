#include "Inspectors/MaterialKeyNotices/UndeclaredKeysNotice.h"

#include "Inspectors/InspectorUIHelpers.h"
#include "Inspectors/MaterialKeyNotices/UnusedValuesNotice.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/MaterialValidation.h"
#include "Rendering/Materials/Shader/ShaderPropertyTable.h"
#include "Types/StringUtils.h"
#include "UI/Controls/InspectorNotice.h"

#include <memory>
#include <utility>

namespace GameEngine::Editor
{
namespace
{

// The class that gives a material notice the inspector's row gap (inspector.css).
constexpr const char* kMaterialNoticeClass = "material-notice";

// The lines that make the surface declare the ignored keys, one per key.
std::string DeclarationLines(const std::vector<const Rendering::ShaderProperty*>& ignored)
{
    std::vector<std::string> lines;
    for (const Rendering::ShaderProperty* property : ignored)
        lines.push_back(Rendering::PropertyDeclarationLine(*property));
    return Join(lines, "\n");
}

} // namespace

std::vector<const Rendering::ShaderProperty*> IgnoredKeysInFile(
    const std::vector<const Rendering::ShaderProperty*>& ignored, const std::vector<std::string>& fileKeys)
{
    std::vector<const Rendering::ShaderProperty*> inFile;
    for (const std::string& key : fileKeys)
        for (const Rendering::ShaderProperty* property : ignored)
            if (property->Name == key)
                inFile.push_back(property);
    return inFile;
}

void AddIgnoredKeysNotice(UIElement* content, const std::vector<const Rendering::ShaderProperty*>& ignored,
                          const MaterialPropertyMap& properties, const std::string& surfaceShader,
                          const std::string& materialFile, std::function<void()> onRemove)
{
    if (ignored.empty())
        return;
    UnusedValuesNotice::Content line;
    for (const Rendering::ShaderProperty* property : ignored)
    {
        line.Names.push_back(property->Name);
        line.ValueSentences.push_back(Rendering::IgnoredValueSentence(*property, properties));
    }
    line.ShaderLines = DeclarationLines(ignored);
    line.ShaderFile = surfaceShader;
    line.MaterialFile = materialFile;
    InspectorUI::AddControl(content, std::make_unique<UnusedValuesNotice>(std::move(line), std::move(onRemove)))
        ->AddClass(kMaterialNoticeClass);
}

void AddUnknownKeysNotice(UIElement* content, const std::vector<std::string>& lines)
{
    if (lines.empty())
        return;
    InspectorUI::AddNotice(content, Join(lines, "\n"), EditorUI::InspectorNotice::Kind::Warning)
        ->AddClass(kMaterialNoticeClass);
}

} // namespace GameEngine::Editor
