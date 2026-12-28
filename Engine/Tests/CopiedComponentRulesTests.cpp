// The rules that a component has to keep so that Scene::CopyEntitySubtrees copies it, and so that a paste and an undo
// leave the state of the running engine with its object. Each test reads the headers of the engine's components, so it
// also finds a new one, and one line here for each exception holds the reason.

#include "CommentStripper.h"
#include "SourceFiles.h"
#include "StructParser.h"

#include "AIECS/AiGroupKnowledge.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Rendering/RenderWorldHooks.h"
#include "PathfindingECS/Systems/NavigationWorldHooks.h"
#include "PhysicsECS/Systems/PhysicsWorldHooks.h"
#include "Scene/RuntimeState.h"
#include "TerrainECS/Systems/TerrainWorldHooks.h"
#include "Types/Fnv1a.h"
#include "Types/StringUtils.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <map>
#include <regex>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
namespace
{

using ComponentScanner::FieldDecl;
using ComponentScanner::ParsedStruct;

struct DeclaredStruct : ParsedStruct
{
    std::string Place; // the file and the line, as a compiler names them
};

// The structs of the engine's component headers, by the name without its namespace.
using ComponentStructs = std::map<std::string, DeclaredStruct>;

// What breaks a rule or has to have a reason: the name as a line of the reasons has it, and its place.
using NamedPlaces = std::map<std::string, std::string>;
using Reasons = std::map<std::string, std::string>;

bool IsHeader(const std::string& extension)
{
    return extension == ".h";
}

ComponentStructs ReadComponentStructs()
{
    ComponentStructs structs;
    const std::filesystem::path engine = std::filesystem::path(GE_REPO_SOURCE_DIR) / "Engine";
    for (const std::filesystem::path& header : ComponentScanner::ListFiles(engine, &IsHeader, "Tests"))
    {
        const std::string path = ComponentScanner::Utf8(header);
        std::string text;
        if (path.find("/Components/") == std::string::npos || path.find("/Tests/") != std::string::npos ||
            !ComponentScanner::ReadText(header, text))
            continue;
        std::vector<ComponentScanner::SourceWarning> warnings;
        for (ParsedStruct& parsed :
             ComponentScanner::StructParser::Parse(ComponentScanner::CommentStripper::Strip(text).Text, warnings))
        {
            const std::string place = path + ":" + std::to_string(parsed.DeclLine);
            const std::string name = parsed.Name;
            structs.insert_or_assign(name, DeclaredStruct{std::move(parsed), place});
        }
    }
    return structs;
}

ECS::ComponentTypeId TypeIdOf(const ParsedStruct& component)
{
    return Hashing::Fnv1a64(component.Namespace + "::" + component.Name);
}

// The names in a type as written: "std::array<ECS::EntityHandle, 4>" holds "std", "array", "ECS" and "EntityHandle".
std::vector<std::string> NamesInType(std::string_view type)
{
    std::vector<std::string> names(1);
    for (const char letter : type)
    {
        if (IsAsciiAlphanumeric(letter) || letter == '_')
            names.back() += letter;
        else if (!names.back().empty())
            names.emplace_back();
    }
    return names;
}

// The fields of `holder` that hold an entity, alone, in an array or in a struct of the component headers.
std::vector<std::string> EntityFieldsOf(const ParsedStruct& holder, const ComponentStructs& structs)
{
    std::vector<std::string> fields;
    for (const FieldDecl& field : holder.Fields)
    {
        const std::vector<std::string> names = NamesInType(field.Type);
        const bool holdsEntity = std::ranges::any_of(names, [&](const std::string& name) {
            const auto element = structs.find(name);
            return name == "EntityHandle" ||
                   (element != structs.end() && name != holder.Name && !EntityFieldsOf(element->second, structs).empty());
        });
        if (holdsEntity)
            fields.push_back(field.Name);
    }
    return fields;
}

// The structs that are the type of a field of another one. Their fields are fields of that one.
std::set<std::string> ElementStructs(const ComponentStructs& structs)
{
    std::set<std::string> elements;
    for (const auto& [holderName, holder] : structs)
        for (const FieldDecl& field : holder.Fields)
            for (const std::string& name : NamesInType(field.Type))
                if (name != holderName && structs.contains(name))
                    elements.insert(name);
    return elements;
}

bool IsHandle(const FieldDecl& field)
{
    const std::vector<std::string> names = NamesInType(field.Type);
    const bool isHandle = std::ranges::any_of(
        names, [](const std::string& name) { return name.ends_with("Handle") && name != "EntityHandle"; });
    const bool isInteger = std::ranges::any_of(
        names, [](const std::string& name) { return name.starts_with("uint") || name.starts_with("int"); });
    return isHandle || (isInteger && (field.Name.find("Handle") != std::string::npos ||
                                      field.Name.find("Generation") != std::string::npos));
}

// The names of the components whose removal releases something in a world of the running engine.
std::set<std::string> ComponentsWithRemoveHook()
{
    ECS::World world;
    Engine::Renderer::RegisterRenderWorldHooks(world);
    TerrainECS::RegisterTerrainWorldHooks(world);
    PhysicsECS::RegisterPhysicsWorldHooks(world);
    PathfindingECS::RegisterNavigationWorldHooks(world);
    AIECS::RegisterAiWorldHooks(world);
    std::set<std::string> names;
    for (const std::string& name : ECS::ComponentRegistry::GetAllComponentNames())
        if (world.HasOnRemoveHook(ECS::ComponentRegistry::GetComponentTypeId(name)))
            names.insert(std::string(UnqualifiedName(name)));
    return names;
}

// The components with a handle or a remove hook: the bytes of each can name what belongs to one object.
NamedPlaces ComponentsWithAHandle(const ComponentStructs& structs)
{
    NamedPlaces found;
    for (const std::string& name : ComponentsWithRemoveHook())
        found.emplace(name, structs.contains(name) ? structs.at(name).Place : "a component outside of Components");
    for (const auto& [name, component] : structs)
        if (std::ranges::any_of(component.Fields, &IsHandle))
            found.emplace(name, component.Place);
    return found;
}

// True when CopiedEntityRuntimeRefs, whose text is `repairs`, writes or removes the component `name` of a copy, or calls
// the owner of the component to do it.
bool IsRepaired(std::string_view repairs, const std::string& name)
{
    if (name == "SplineComponent")
        return repairs.find("SplineECS::GiveCopyItsOwnSpline(world, copy)") != std::string_view::npos;
    for (const std::string& step : {"Components::" + name + " updated = ", "(copy, Components::" + name + "{})",
                                    "RemoveComponentImmediate<Components::" + name + ">(copy)",
                                    "ForgetRuntimeState<Components::" + name + ">(world, copy)"})
        if (repairs.find(step) != std::string_view::npos)
            return true;
    return false;
}

// Fails once for each of `found` with no line in `reasons`, and once for each line that is not needed. `listName` is the
// name of the list in this file, and `advice` tells the author of the component what to do.
void ExpectEachHasAReason(const NamedPlaces& found, const Reasons& reasons, std::string_view listName,
                          std::string_view advice)
{
    for (const auto& [name, place] : found)
        if (!reasons.contains(name))
            ADD_FAILURE() << place << ": " << name << " " << advice << " If that is right, add {\"" << name
                          << "\", \"<why>\"} to " << listName << " in Engine/Tests/CopiedComponentRulesTests.cpp.";
    for (const auto& [name, reason] : reasons)
        if (!found.contains(name))
            ADD_FAILURE() << listName << " has a line for " << name << ", which needs none now: remove the line.";
}

} // namespace

// A copy of an object names its own parts only where a field table tells which bytes are an entity. A new component fails
// here until it has a field table (the component scanner makes one, or its scene schema registers one) or a line.
TEST(CopiedComponentRules, EachFieldThatHoldsAnEntityIsInAFieldTable)
{
    const std::string events = "the events of one step, which the next step writes again";
    const Reasons kNotFollowed = {
        {"PhysicsContactEventsBuffer.events", events},
        {"PhysicsContactEventsBuffer.stepEvents", events},
        {"PhysicsTriggerEventsBuffer.events", events},
        {"PhysicsTriggerEventsBuffer.stepEvents", events},
        {"TerrainPlanetPageCollider.TerrainEntity", "TerrainPhysicsSystem removes the copy of a collider that it made"},
    };
    const ComponentStructs structs = ReadComponentStructs();
    ASSERT_TRUE(structs.contains("Parent"));
    const std::set<std::string> elements = ElementStructs(structs);

    NamedPlaces notFollowed;
    for (const auto& [name, component] : structs)
    {
        if (elements.contains(name))
            continue;
        std::vector<ECS::EntityFieldRun> followed;
        ECS::ComponentFieldRegistry::AppendEntityFields(TypeIdOf(component), followed);
        for (const std::string& field : EntityFieldsOf(component, structs))
            if (std::ranges::none_of(followed, [&](const ECS::EntityFieldRun& run) { return run.Field == field; }))
                notFollowed.emplace(name + "." + field, component.Place);
    }

    ExpectEachHasAReason(notFollowed, kNotFollowed, "kNotFollowed",
                         "holds an entity and is in no field table, so a copy of an object still names the entity of "
                         "the original. Declare the component in Engine/Modules/<Module>/Include/Components, where the "
                         "component scanner makes the table for a handle, a C array of handles and a C array of structs. "
                         "Or register a table beside the scene schema, as AiAgentSceneSchema.cpp does (kCopiedFields).");
}

// A copy has the bytes of the original, so a handle in them is still the original's: the end of one takes what both use.
// A new component with a handle or a remove hook fails here until CopiedEntityRuntimeRefs repairs it or a line tells why
// a copy may keep the bytes.
TEST(CopiedComponentRules, EachComponentWithAHandleIsRepairedInACopy)
{
    const Reasons kKept = {
        {"AiGroup", "the knowledge is found by the entity and the handle, so the copy gets its own at its first AI tick"},
        {"AnimatorRef", "the playback that the hook releases is found by the entity, and a copy has none yet"},
        {"HumanoidRetargeterComponent", "the playback that the hook releases is found by the entity, as of AnimatorRef"},
        {"MeshRenderer", "meshGpuHandleId names the mesh that every user of the model shares"},
    };
    std::string repairs;
    ASSERT_TRUE(ComponentScanner::ReadText(std::filesystem::path(GE_REPO_SOURCE_DIR) /
                                               "Engine/Source/Scene/CopiedEntityRuntimeRefs.h",
                                           repairs));

    const NamedPlaces withHandle = ComponentsWithAHandle(ReadComponentStructs());
    ASSERT_TRUE(withHandle.contains("PhysicsBody"));
    NamedPlaces kept;
    for (const auto& [name, place] : withHandle)
        if (!IsRepaired(repairs, name))
            kept.emplace(name, place);

    ExpectEachHasAReason(kept, kKept, "kKept",
                         "has a handle or a remove hook. A copy has the bytes of the original, so the end of one takes "
                         "what both use. Add a step to CopiedEntityRuntimeRefs::Repair in "
                         "Engine/Source/Scene/CopiedEntityRuntimeRefs.h: write the component of the copy with the "
                         "handle cleared, or remove it when its owner makes it again.");
}

// A paste, a reset and an undo write the bytes of another object or of another time, and nothing frees the handle that
// they write over. So each handle field has to be in Scene::TakeRuntimeState. IsHandle goes by the type and the name of
// a field, so a new number such as Animator::graphRuntimeId is not seen here.
TEST(CopiedComponentRules, EachHandleStaysWithItsObjectWhenItsValuesAreWritten)
{
    const std::string hidden = "the Inspector hides it, so no paste, reset or undo writes its bytes on their own";
    const std::string made = "TerrainPhysicsSystem makes the object, which no user edits";
    const std::string byEntity = "the playback that the hook releases is found by the entity";
    const Reasons kWritten = {
        {"AnimatorRef", byEntity},
        {"HeightFieldColliderShape", hidden},
        {"HumanoidRetargeterComponent", byEntity},
        {"MeshColliderShape", hidden},
        {"MeshGPUData", hidden},
        {"MeshRenderer", "meshGpuHandleId names the mesh that every user of the model shares"},
        {"NavigationAgentState", hidden + ". The undo of a delete clears it (DeleteEntitiesCommand)"},
        {"SkeletonRef", hidden},
        {"TerrainPageCollider", made},
        {"TerrainPlanetPageCollider", made},
    };
    // The header comes first: TakeRuntimeState of a terrain only calls the function there.
    std::string takes;
    for (const char* file : {"Engine/Modules/TerrainECS/Include/TerrainECS/TerrainRenderPublication.h",
                             "Engine/Source/Scene/RuntimeState.cpp"})
    {
        std::string text;
        ASSERT_TRUE(ComponentScanner::ReadText(std::filesystem::path(GE_REPO_SOURCE_DIR) / file, text)) << file;
        takes += text;
    }

    const ComponentStructs structs = ReadComponentStructs();
    NamedPlaces written;
    for (const auto& [name, place] : ComponentsWithAHandle(structs))
    {
        const auto component = structs.find(name);
        if (component == structs.end() || !Scene::HasRuntimeState(TypeIdOf(component->second)))
        {
            written.emplace(name, place);
            continue;
        }
        const std::size_t begin = takes.find("(Components::" + name + "& ");
        ASSERT_NE(begin, std::string::npos) << "no TakeRuntimeState for " << name;
        const std::string take = takes.substr(begin, takes.find("\n}", begin) - begin);
        for (const FieldDecl& field : component->second.Fields)
            if (IsHandle(field) && !std::regex_search(take, std::regex("owner\\." + field.Name + "\\b")))
                written.emplace(name + "." + field.Name, place);
    }

    ExpectEachHasAReason(written, kWritten, "kWritten",
                         "has a handle or a remove hook, and Scene::TakeRuntimeState does not take it. A paste or an "
                         "undo then writes the handle of another object or of another time over the object's own. "
                         "Add the component or the field to Engine/Source/Scene/RuntimeState.cpp.");
}

} // namespace GameEngine
