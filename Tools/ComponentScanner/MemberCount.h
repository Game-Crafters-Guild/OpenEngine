#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace GameEngine::ComponentScanner
{

// A struct with the number of the members that the scanner read, and the line that the compiler names when the number is wrong:
// the one of the struct, or of a member that the scanner cannot read.
struct CountedStruct
{
    std::string CppName;
    std::string File;
    int Line = -1;
    std::size_t MemberCount = 0;
};

namespace MemberCount
{

// C++ text that stops the compiler at a struct with more or fewer members than the scanner found, once for each line. The
// scanner reads text and does not expand macros, so it can miss a member, and then nothing else says that the member is lost.
// The text holds #line directives and belongs in no namespace, once at the end of a file.
std::string EmitChecks(const std::vector<CountedStruct>& structs);

} // namespace MemberCount

} // namespace GameEngine::ComponentScanner
