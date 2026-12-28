#pragma once

#include "ModuleFile.h"
#include "ReflectedModel.h"
#include "TypeHierarchy.h"

#include <ostream>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::ComponentScanner
{

// One function that the engine calls on a user system (UserSystemAdapter in GameSDK/System.h), with the
// declaration that a system writes for it.
struct SystemHook
{
    std::string_view Name;
    std::string_view Declaration;
};

// The base that marks a user system, as the module build gives it to --detect-system-base, and the CRTP base for per-entity
// systems (ECS::EntitySystem<Self>), which derives from it.
inline constexpr std::string_view kSystemBase = "SystemBase";
inline constexpr std::string_view kEntitySystemBase = "EntitySystem";

// One mistake in a constant of a user system: the concept in ECS::Detail (GameSDK/System.h) that is false for it, and the
// words of the error after "the system '<name>' ". A check with a Type is only for a constant declared with this type.
struct SystemConstantCheck
{
    std::string_view Constant;
    std::string_view Concept;
    std::string_view Mistake;
    std::string_view Type = {};
    // Takes the place of Concept in a system whose OnFixedUpdate has an assert of its own.
    std::string_view ConceptBesideTheStepHook = {};
    // The constant is no mistake in a base, because the system that inherits it can use it.
    bool IsFineInABase = false;
};

// The mistakes in user systems that compile and then do nothing: a hook or a constant that no name matches, a ForEach
// behind a hook of the system's own, and a system that the scanner cannot register. Wrong parameters of a hook and a wrong
// constant are not found here: the generated registration asks the compiler (ReflectionEmitter::EmitSystemRegistrationCpp).
namespace SystemChecks
{

// The hook named `name`, or null. The view members live as long as the program.
const SystemHook* FindHook(std::string_view name);

// A struct whose hooks and constants a system has: the system itself, with an empty Base, or a base of the module's own that
// is a system too, with its name. File is the index of its file, and Inherited is what the struct inherits.
struct SystemPart
{
    ParsedStruct Struct;
    std::string Base;
    std::size_t File = 0;
    Ancestry Inherited;
    bool IsTemplate = false;
};

// The parts of the system `system` of files[file], the nearest first. Any other base has functions and constants of its own.
std::vector<SystemPart> FindParts(const std::vector<ModuleFile>& files, std::size_t file, const ParsedStruct& system,
                                  const TypeHierarchy& types, std::string_view systemBase);

// Adds to `system` each hook that the body of `declaring` declares, and the checks of each constant that it names.
// `declaring` is a part of the system, the nearest first: a member that `system` has already hides the one in `declaring`.
// The compiler decides whether the name is the constant or a member of the game's own.
void AddChecks(const ModuleFile& file, const SystemPart& declaring, ReflectedSystem& system);

// Adds to `system`, whose parts are `parts`, the checks that the engine runs the ForEach of a per-entity system, and runs the
// ForEach of a base for one of the two only.
void AddForEachChecks(const std::vector<ModuleFile>& files, const std::vector<SystemPart>& parts, const TypeHierarchy& types,
                      ReflectedSystem& system);

// True for a type that inherits `systemBase` or ECS::EntitySystem<Self>.
bool IsSystem(const Ancestry& ancestry, std::string_view systemBase);

// Writes one "error: <file>:<line>: ..." or "warning: <file>:<line>: ..." with the fix to `err` for each mistake
// in the module's `files`. `types` holds the types of its headers. Returns false when one is an error.
bool Report(const std::vector<ModuleFile>& files, const TypeHierarchy& types, std::string_view systemBase, std::ostream& err);

} // namespace SystemChecks

} // namespace GameEngine::ComponentScanner
