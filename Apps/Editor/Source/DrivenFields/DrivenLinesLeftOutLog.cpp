#include "DrivenFields/DrivenLinesLeftOutLog.h"

#include "ECS/Component/ComponentRegistry.h"
#include "Editor/Entities/EntityDisplayName.h"
#include "Logger/Logger.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <vector>

namespace GameEngine::Editor
{
namespace
{
// The name of the driver's component: its scene token, else its registered name.
std::string_view DriverTypeName(ECS::ComponentTypeId type)
{
    if (const std::string_view token = Scene::SceneSchemaRegistry::SchemaTokenForComponentType(type); !token.empty())
        return token;
    const ECS::ComponentRegistry::ComponentInfo* info = ECS::ComponentRegistry::GetComponentInfo(type);
    return info ? std::string_view(info->Name) : std::string_view();
}

// The sentence for the lines of one target that one driver sets: Saved "Main.scene" without 2 lines that Sky
// Environment "Sky" sets each frame: Light.color and Transform.rotation of "Sun".
std::string DescribeDriverLines(const ECS::World& world, std::string_view documentName,
                                const Scene::DrivenLineLeftOut& first, const std::vector<std::string>& keys)
{
    const std::string driverType = ComponentTypeNameAsWords(DriverTypeName(first.DriverType));
    return "Saved \"" + std::string(documentName) + "\" without " + FormatCount(keys.size(), "line", "lines") +
           " that " + driverType + " \"" + EntityDisplayName(world, first.Driver) +
           "\" sets each frame: " + Join(keys, ", ", " and ") + " of \"" + EntityDisplayName(world, first.Entity) +
           "\".";
}

// One sentence for each driver and target, in the order of their first line, joined by a space.
std::string DescribeLinesLeftOut(const ECS::World& world, std::string_view documentName,
                                 std::span<const Scene::DrivenLineLeftOut> lines)
{
    std::string text;
    std::vector<bool> described(lines.size(), false);
    for (std::size_t index = 0; index < lines.size(); ++index)
    {
        if (described[index])
            continue;
        std::vector<std::string> keys;
        for (std::size_t other = index; other < lines.size(); ++other)
        {
            if (lines[other].Driver != lines[index].Driver || lines[other].Entity != lines[index].Entity)
                continue;
            keys.push_back(lines[other].Key);
            described[other] = true;
        }
        if (!text.empty())
            text.push_back(' ');
        text += DescribeDriverLines(world, documentName, lines[index], keys);
    }
    return text;
}
} // namespace

void DrivenLinesLeftOutLog::OnDocumentSaved(const std::filesystem::path& document, const ECS::World& world,
                                            std::span<const Scene::DrivenLineLeftOut> lines)
{
    if (lines.empty() || !m_LoggedDocuments.Insert(PathToUtf8(document.lexically_normal())))
        return;
    Logger::Log::Info("{}", DescribeLinesLeftOut(world, PathToUtf8(document.filename()), lines));
}

} // namespace GameEngine::Editor
