#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::ComponentScanner
{

// A line that makes names of another namespace visible in Scope, the namespace that holds the line:
// "using namespace Left;" (no Alias, Target "Left"), "using Left::Same;" (Alias "Same", Target "Left::Same") and
// "namespace Data = Core::Data;" (Alias "Data", Target "Core::Data").
struct NameImport
{
    std::string Scope;
    std::string Alias;
    std::string Target;

    bool operator==(const NameImport&) const = default;

    // The name that `written` stands for through this line, or nullopt: "Data::Stat" is "Core::Data::Stat".
    std::optional<std::string> Resolve(std::string_view written) const;
};

// The imports in comment-stripped source. A line in a class or a function body is for that body only, so it is left out.
std::vector<NameImport> FindNameImports(std::string_view strippedSource);

} // namespace GameEngine::ComponentScanner
