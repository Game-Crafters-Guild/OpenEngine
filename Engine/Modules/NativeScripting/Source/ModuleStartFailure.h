#pragma once

#include "NativeScripting/NativeScriptingABI.h"

#include <filesystem>
#include <string>

namespace GameEngine
{
namespace NativeScripting
{

// What failed in the start code of a module and where, for a text that goes on with the next step of the user. The
// place is the innermost function of a source below `sourceDir`, else the innermost one of the module that has a
// source. It needs the debug data of the module and the image `image` in the process.
std::string DescribeModuleStartFailure(const GE_ModuleStartFailure& failure, const std::filesystem::path& image,
                                       const std::filesystem::path& sourceDir);

} // namespace NativeScripting
} // namespace GameEngine
