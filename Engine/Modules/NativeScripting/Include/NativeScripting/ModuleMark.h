#pragma once

#include "NativeScripting/NativeScriptingABI.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace GameEngine
{
namespace NativeScripting
{

/// What the file of a native module says about its engine.
struct ModuleMarkRead
{
    bool IsReadable = false; // False when the file does not open or read, for example while another program holds it.
    std::optional<GE_ModuleMark> Mark; // nullopt also when a readable file has none.
};

/// Reads the mark in the file of a native module. It loads nothing, and it reads a module of each platform on each
/// platform.
ModuleMarkRead ReadModuleMark(const std::filesystem::path& module);

/// Why the module that `read` is of does not load where `host` is needed, for the log; empty when it loads, and then
/// `read` has a mark. For a file that is not readable the text also says what the user does. The package definitions
/// are not compared, because only the owner of the module's build knows them.
std::string DescribeModuleMarkMismatch(const GE_ModuleMark& host, const ModuleMarkRead& read);

/// GE_ModuleMark::PackageDefinitions of a module that is compiled with `definitions`, in this order.
std::uint64_t HashPackageDefinitions(const std::vector<std::string>& definitions);

/// The value of GE_MODULE_PACKAGE_DEFINITIONS for `definitions`.
std::string JoinPackageDefinitions(const std::vector<std::string>& definitions);

} // namespace NativeScripting
} // namespace GameEngine
