#pragma once

#include "ECS/ECS.h"
#include "Types/Types.h"

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::Scene
{

// The full name in a file of the component that the registry has under `canonicalName`: "Combat::Health" for
// "Combat.Health", and "::Health" for "Health".
std::string FullNameInFile(std::string_view canonicalName);

// The names that scene files give to the reflected components. A component has its short name, "Health". When several
// components claim one short name, a component of the engine has it, and each other one has its full name: its
// namespaces and its name with "::" between them, "Combat::Health", also for C#. The full name of a component in no
// namespace is "::Health". Two components of a game with one short name both have their full name, so the names do not
// depend on the order in which modules load.
// Only living components share a name. A component that the last load of its module does not have stays registered, and
// an entity can hold it until the program ends: it keeps the name that it had, and no name in a file means it while a
// living component claims that name. Private to the scene IO sources.
class SceneComponentNames
{
  public:
    // The component of each hand-written scene format, by the name of the format in lower case.
    using FormatTypes = FastHashMap<std::string, ECS::ComponentTypeId>;

    SceneComponentNames() = default;
    // The names of the components that are registered now. The names of `formats` are taken.
    explicit SceneComponentNames(const FormatTypes& formats);

    // The name of `type` in a file. Empty for a type that has a scene format, that no scene saves, or that has no field
    // table.
    std::string_view FileNameOf(ECS::ComponentTypeId type) const;

    // The full name of `type`, or empty when it has no field table.
    std::string_view FullNameOf(ECS::ComponentTypeId type) const;

    // The component that `name`, in lower case, names in a file, or 0. A full name names only its own component.
    ECS::ComponentTypeId Find(std::string_view name) const;

    // The components that the short name `name`, in lower case, can mean when it can mean several; else empty. In the
    // order of their full names.
    std::span<const ECS::ComponentTypeId> FindUnclear(std::string_view name) const;

    // Each name in a file that can mean only components that `isWanted` accepts, in lower case.
    std::vector<std::string> NamesOf(bool (*isWanted)(ECS::ComponentTypeId)) const;

  private:
    struct Names
    {
        std::string Full;
        std::string InFile;
    };

    FastHashMap<ECS::ComponentTypeId, Names> m_ByType;
    FastHashMap<std::string, ECS::ComponentTypeId> m_ByFullName; // in lower case
    // In lower case: the only component that the short name means, or each one that it can mean.
    FastHashMap<std::string, std::vector<ECS::ComponentTypeId>> m_ByShortName;
};

} // namespace GameEngine::Scene
