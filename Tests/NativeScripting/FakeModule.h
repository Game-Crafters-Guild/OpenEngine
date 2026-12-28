#pragma once

// Stand-ins for what a module build and an engine build make: the bytes of a module that is no library and has a mark,
// and the header with the numbers of the engine. They are enough for every decision that comes before the load.

#include "NativeScripting/BuildCacheRecord.h" // ToHexDigest
#include "NativeScripting/EngineBuildIdentity.h"
#include "NativeScripting/ModuleMark.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::NativeScripting::Testing
{

/// The mark of a runtime module that is built for this engine with `packageDefinitions`.
inline GE_ModuleMark MarkForThisEngine(const std::vector<std::string>& packageDefinitions = {})
{
    GE_ModuleMark mark = HostModuleMark(/*editorInterface=*/0u);
    mark.PackageDefinitions = HashPackageDefinitions(packageDefinitions);
    return mark;
}

/// The mark of a runtime module that is built for another engine version.
inline GE_ModuleMark MarkForAnotherEngine()
{
    GE_ModuleMark mark = MarkForThisEngine();
    mark.EngineInterface ^= 1u;
    return mark;
}

/// `text` and the mark. The system loader refuses these bytes, so a test counts the attempts to load them.
inline std::string FakeModule(const GE_ModuleMark& mark = MarkForThisEngine(), std::string_view text = "not-a-real-dll")
{
    std::string bytes(text);
    bytes.append(reinterpret_cast<const char*>(&mark), sizeof(mark));
    return bytes;
}

/// Writes `mark` over the mark in the file of a built module. False when the file has none.
inline bool ReplaceMark(const std::filesystem::path& module, const GE_ModuleMark& mark)
{
    std::ifstream in(module, std::ios::binary);
    std::string bytes(std::istreambuf_iterator<char>(in), {});
    in.close();
    const std::string_view magic(mark.Magic, sizeof(mark.Magic));
    const std::size_t at = bytes.find(magic);
    if (at == std::string::npos)
        return false;
    bytes.replace(at, sizeof(mark), reinterpret_cast<const char*>(&mark), sizeof(mark));
    std::ofstream(module, std::ios::binary | std::ios::trunc) << bytes;
    return true;
}

/// The EngineInterface.h of an SDK of this engine.
inline std::string EngineInterfaceText()
{
    return "#define GE_ENGINE_INTERFACE 0x" + ToHexDigest(EngineInterface()) +
           "ull\n#define GE_EDITOR_INTERFACE 0x1ull\n#define GE_COMPONENT_SCANNER 0x1ull\n";
}

} // namespace GameEngine::NativeScripting::Testing
