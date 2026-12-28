#include "NativeScripting/UserModuleHandle.h"

#include <algorithm>
#include <limits>
#include <utility>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <dlfcn.h>
#  if defined(__APPLE__)
#    include "MachOLoadCommands.h"
#  elif defined(__linux__)
#    include <link.h>
#  endif
#endif

namespace GameEngine
{
namespace NativeScripting
{

#if defined(_WIN32)
namespace
{
std::string FormatLastWin32Error()
{
    const DWORD code = ::GetLastError();
    if (code == 0)
        return {};
    LPSTR buffer = nullptr;
    const DWORD len = ::FormatMessageA(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPSTR>(&buffer), 0, nullptr);
    std::string message = (len && buffer) ? std::string(buffer, len) : "unknown error";
    if (buffer)
        ::LocalFree(buffer);
    while (!message.empty() && (message.back() == '\n' || message.back() == '\r' || message.back() == ' '))
        message.pop_back();
    return message;
}
} // namespace
#elif defined(__APPLE__)
namespace
{
// The bytes from the Mach-O header at `base` to the end of the last segment. The loader keeps the distances between the
// segments, so the range also holds the gaps. For a library file only: a program has __PAGEZERO, and an image of the
// shared cache has its segments far apart.
std::uint64_t MappedImageSize(const void* base)
{
    const auto* header = static_cast<const mach_header_64*>(base);
    if (header->magic != MH_MAGIC_64)
        return 0;
    std::uint64_t begin = std::numeric_limits<std::uint64_t>::max();
    std::uint64_t end = 0;
    ForEachLoadCommand(reinterpret_cast<const unsigned char*>(header + 1), header->ncmds, header->sizeofcmds,
                       [&begin, &end](const load_command& command)
                       {
                           if (command.cmd != LC_SEGMENT_64 || command.cmdsize < sizeof(segment_command_64))
                               return true;
                           const auto& segment = reinterpret_cast<const segment_command_64&>(command);
                           begin = (std::min)(begin, segment.vmaddr);
                           end = (std::max)(end, segment.vmaddr + segment.vmsize);
                           return true;
                       });
    return end > begin ? end - begin : 0;
}
} // namespace
#elif defined(__linux__)
namespace
{
struct ImageSearch
{
    std::uint64_t Base = 0;
    std::uint64_t Size = 0;
};

// Sets the size when `object` is the image at the searched base: the bytes from that base to the end of the last
// loaded segment. The loader keeps the distances between the segments, so the range also holds the gaps.
int MatchImage(dl_phdr_info* object, std::size_t, void* userData)
{
    auto& search = *static_cast<ImageSearch*>(userData);
    std::uint64_t end = 0;
    bool holdsBase = false;
    for (int i = 0; i < object->dlpi_phnum; ++i)
    {
        const ElfW(Phdr)& segment = object->dlpi_phdr[i];
        if (segment.p_type != PT_LOAD)
            continue;
        const std::uint64_t segmentBegin = object->dlpi_addr + segment.p_vaddr;
        const std::uint64_t segmentEnd = segmentBegin + segment.p_memsz;
        holdsBase = holdsBase || (search.Base >= segmentBegin && search.Base < segmentEnd);
        end = (std::max)(end, segmentEnd);
    }
    if (!holdsBase)
        return 0;
    search.Size = end - search.Base;
    return 1;
}
} // namespace
#endif

UserModuleHandle::UserModuleHandle(const std::filesystem::path& path)
    : m_Path(path)
{
#if defined(_WIN32)
    m_Handle = ::LoadLibraryW(path.c_str());
    if (!m_Handle)
        m_LastError = FormatLastWin32Error();
#else
    m_Handle = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!m_Handle)
    {
        const char* err = ::dlerror();
        m_LastError = err ? err : "dlopen failed";
    }
#endif
}

UserModuleHandle::~UserModuleHandle()
{
    Reset();
}

UserModuleHandle::UserModuleHandle(UserModuleHandle&& other) noexcept
    : m_Handle(other.m_Handle)
    , m_Path(std::move(other.m_Path))
    , m_LastError(std::move(other.m_LastError))
{
    other.m_Handle = nullptr;
}

UserModuleHandle& UserModuleHandle::operator=(UserModuleHandle&& other) noexcept
{
    if (this != &other)
    {
        Reset();
        m_Handle = other.m_Handle;
        m_Path = std::move(other.m_Path);
        m_LastError = std::move(other.m_LastError);
        other.m_Handle = nullptr;
    }
    return *this;
}

void* UserModuleHandle::GetSymbol(const char* name) const
{
    if (!m_Handle || !name)
        return nullptr;
#if defined(_WIN32)
    return reinterpret_cast<void*>(::GetProcAddress(static_cast<HMODULE>(m_Handle), name));
#else
    return ::dlsym(m_Handle, name);
#endif
}

std::uint64_t UserModuleHandle::ImageBase() const
{
#if defined(_WIN32)
    // An HMODULE IS the image base on Windows.
    return reinterpret_cast<std::uint64_t>(m_Handle);
#else
    // A dlopen handle is not the base; Dl_info on any symbol of the module is.
    if (!m_Handle)
        return 0;
    Dl_info info{};
    void* anySymbol = ::dlsym(m_Handle, "GE_UserModule_Mark");
    if (!anySymbol || !::dladdr(anySymbol, &info))
        return 0;
    return reinterpret_cast<std::uint64_t>(info.dli_fbase);
#endif
}

std::uint64_t UserModuleHandle::ImageSize() const
{
#if defined(_WIN32)
    if (!m_Handle)
        return 0;
    const auto* base = static_cast<const unsigned char*>(m_Handle);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return 0;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return 0;
    return nt->OptionalHeader.SizeOfImage;
#elif defined(__APPLE__)
    const std::uint64_t base = ImageBase();
    return base ? MappedImageSize(reinterpret_cast<const void*>(base)) : 0;
#elif defined(__linux__)
    ImageSearch search{ImageBase()};
    if (search.Base)
        ::dl_iterate_phdr(&MatchImage, &search);
    return search.Size;
#else
    // The web build loads no module at run time (Platform::SupportsDynamicNativeModules).
    return 0;
#endif
}

bool UserModuleHandle::IsFileMapped(const std::filesystem::path& path)
{
#if defined(_WIN32)
    // The loader keeps full paths with backslashes; the stamp of a build has slashes.
    return ::GetModuleHandleW(std::filesystem::path(path).make_preferred().c_str()) != nullptr;
#else
    // RTLD_NOLOAD maps nothing; a handle that it gives is one reference more.
    void* handle = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD);
    if (handle)
        ::dlclose(handle);
    return handle != nullptr;
#endif
}

void UserModuleHandle::Reset()
{
    if (!m_Handle)
        return;
#if defined(_WIN32)
    ::FreeLibrary(static_cast<HMODULE>(m_Handle));
#else
    ::dlclose(m_Handle);
#endif
    m_Handle = nullptr;
}

} // namespace NativeScripting
} // namespace GameEngine
