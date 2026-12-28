#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::ComponentScanner
{

// One alias: its simple name, its target as written (trimmed), and the offset and the 1-based line of its keyword.
struct TypeAlias
{
    std::string Name;
    std::string Target;
    std::size_t Offset = 0;
    int Line = -1;
};

// Collects the `using Name = Target;` and `typedef Target Name;` declarations from COMMENT-STRIPPED source so a field
// typed through an alias (`MaterialRef`, an alias of `AssetRef<AssetType::Material>`)
// resolves to the kind of its target.
namespace TypeAliasScanner
{
std::vector<TypeAlias> Scan(std::string_view strippedSource);
}

} // namespace GameEngine::ComponentScanner
