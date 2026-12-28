#pragma once

// UserModuleHandle — RAII wrapper over an OS dynamic-library handle.
//
// Loads a built user-script DLL (LoadLibraryW / dlopen), resolves its exported
// symbols (GetProcAddress / dlsym), and frees it on destruction (FreeLibrary /
// dlclose). Move-only. Engine-internal — NOT part of the user-facing ABI.
//
// C9 defines it; it is first used when C10 compiles and loads a user DLL and
// resolves the NativeScriptingABI exports. The native OS handle is held as an
// opaque void* so this header stays free of <windows.h>.

#include "Types/Types.h"

#include <cstdint>
#include <filesystem>
#include <string>

namespace GameEngine
{
namespace NativeScripting
{

class UserModuleHandle
{
public:
    UserModuleHandle() = default;
    explicit UserModuleHandle(const std::filesystem::path& path);
    ~UserModuleHandle();

    UserModuleHandle(const UserModuleHandle&) = delete;
    UserModuleHandle& operator=(const UserModuleHandle&) = delete;
    UserModuleHandle(UserModuleHandle&& other) noexcept;
    UserModuleHandle& operator=(UserModuleHandle&& other) noexcept;

    bool IsValid() const { return m_Handle != nullptr; }
    const std::filesystem::path& Path() const { return m_Path; }

    // Empty on success; the OS error string when the last load failed.
    const std::string& LastError() const { return m_LastError; }

    // Resolve an exported symbol by name; null if the module is invalid or the
    // symbol is absent.
    void* GetSymbol(const char* name) const;

    template <class Fn>
    Fn GetFunction(const char* name) const
    {
        return reinterpret_cast<Fn>(GetSymbol(name));
    }

    // The mapped image's address range, from its first byte to the end of its last segment: the code and static data of
    // the module lie inside. {0, 0} when the module is not loaded or, off Windows, does not export its mark.
    // A caller can run inside DLL_PROCESS_ATTACH, so Windows reads the mapped headers and never asks the loader.
    std::uint64_t ImageBase() const;
    std::uint64_t ImageSize() const;

    // True while the process holds the image of the file `path`, also after the last handle to it is gone: macOS never
    // unmaps an image with a thread_local. A new handle to such a file gets the old image, whose static initializers do
    // not run again.
    static bool IsFileMapped(const std::filesystem::path& path);

    // Free the library now (also done by the destructor). IsValid() is false after.
    void Reset();

    // Gives up the library and leaves its image in the process until the process ends. IsValid() is false after.
    void LeaveMapped() { m_Handle = nullptr; }

private:
    void* m_Handle = nullptr; // HMODULE (Windows) / dlopen handle (POSIX)
    std::filesystem::path m_Path;
    std::string m_LastError;
};

} // namespace NativeScripting
} // namespace GameEngine
