#pragma once

// Which engine is running: its public interface and its build configuration.

#include "NativeScripting/NativeScriptingABI.h"

#include <cstdint>
#include <string_view>

namespace GameEngine
{
namespace NativeScripting
{

/// GE_ENGINE_INTERFACE of the engine image that this code is linked into: a number for the content of the
/// public headers and definitions that it was compiled with (cmake/WriteEngineInterface.cmake). A module or a
/// program with another number can have other class layouts, so it must not use this engine.
std::uint64_t EngineInterface();

/// The mark that a module needs to load into this engine. `editorInterface` is the number of the editor that
/// runs (its GE_EDITOR_INTERFACE), 0 in a Player, which loads no Editor-kind module.
GE_ModuleMark HostModuleMark(std::uint64_t editorInterface);

/// The build configuration ("Debug", "DebugFast", "Release", ...) of the engine image this code
/// is linked into. Each configuration keeps its own native module cache (NativeModuleCacheDir).
std::string_view EngineBuildConfiguration();

} // namespace NativeScripting
} // namespace GameEngine
