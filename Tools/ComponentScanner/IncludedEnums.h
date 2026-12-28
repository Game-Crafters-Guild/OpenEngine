#pragma once

#include "ReflectedModel.h"

#include <cstddef>
#include <filesystem>
#include <ostream>
#include <vector>

namespace GameEngine::ComponentScanner
{

// The fields of one reflected struct whose type no scanned header explains: an enum that they name may be declared in a
// header that the struct's header includes.
struct UnresolvedFields
{
    const ReflectedStruct* Component = nullptr;
    std::vector<ReflectedField*> Fields;
};

// The include folders of a scan, in search order, and those of them that another build scans.
struct IncludeFolders
{
    std::vector<std::filesystem::path> Searched;
    std::vector<std::filesystem::path> ScannedByOthers;
};

// The headers that a lookup reached through the includes, without the scanned ones.
struct ReachedHeaders
{
    // Each of them: an edit of one can change the result of the lookup.
    std::vector<std::filesystem::path> Files;
    // The number of them whose types the lookup read. The others do not have the name of a field's type in their text.
    std::size_t Parsed = 0;
};

namespace IncludedEnums
{
// Gives each unresolved field that names an enum that enum (ReflectedField::IncludedEnum). The name is looked up from
// the component's scope (ScopeLookup), among the types that the component's header and the headers that it includes
// (IncludeGraph) declare. The generated table holds one enum per simple name, so two different enums that the fields
// name under one simple name are left out, with a warning that names both headers. A marker mistake in an included
// header is reported, unless the header is in a folder that another build scans: that build reports it. `headers` are
// the scanned headers (ReflectedStruct::Source).
ReachedHeaders Resolve(const std::vector<UnresolvedFields>& unresolved, const std::vector<ComponentHeader>& headers,
                       const IncludeFolders& folders, EnumTable& enums, std::ostream& err);
}

} // namespace GameEngine::ComponentScanner
