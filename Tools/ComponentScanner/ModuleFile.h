#pragma once

#include "CommentStripper.h"
#include "StructParser.h"

#include <string>
#include <vector>

namespace GameEngine::ComponentScanner
{

// One file of a user module: its path as the messages print it, its stripped source and the structs of it.
struct ModuleFile
{
    std::string Path;
    bool IsHeader = false;
    StrippedSource Source;
    std::vector<ParsedStruct> Structs;
    // False for a file that the build does not compile. It is not in the list of the files of the build (--build-file-list), and
    // no file of the build includes it. The second point is known only for a header with a GE_REGISTER_ line.
    bool IsInBuild = true;
};

} // namespace GameEngine::ComponentScanner
