#pragma once

#include "ModuleFile.h"
#include "TypeHierarchy.h"

#include <cstddef>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::ComponentScanner
{

// A type that inherits an engine base and that the scan does not register, because it reads only the structs of a header
// that are in a namespace. Reason and Fix are the two parts of the message.
struct UnregisteredType
{
    std::string Name;
    std::string CppName;
    std::string Reason;
    std::string Fix;
    // The type in the text of its file, from its keyword to the end of its body.
    std::size_t Begin = 0;
    std::size_t End = 0;
    int Line = -1;
    bool InUnnamedNamespace = false;
};

// The unregistered types of `file`, the file `index` of the module, that inherit one of `engineBases`. `types` holds the types
// of the headers. `kind` is the word for a type in the message: "component" or "system". A template is a base for other types
// and a type in a function body is local, so neither is in the list.
std::vector<UnregisteredType> FindUnregisteredTypes(const ModuleFile& file, std::size_t index, const TypeHierarchy& types,
                                                    std::initializer_list<std::string_view> engineBases, std::string_view kind);

} // namespace GameEngine::ComponentScanner
