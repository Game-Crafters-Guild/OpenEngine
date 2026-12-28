// The default std::pmr resource of a hooked process on Windows. It allocates through the hooked
// operator new; the runtime's own resource allocates inside MSVCP140_1.dll, past the hook. Only
// AllocationHook.cpp and ProductionAllocationHook.cpp include it: a hot reload unloads a user module.

#include <cstddef>
#include <memory_resource>
#include <new>

#if defined(_WIN32)

namespace
{

class HookedDefaultResource final : public std::pmr::memory_resource
{
  private:
    // An over-aligned request takes the aligned form, as the runtime's resource does, so each
    // block goes back to the free function that matches its allocation.
    void* do_allocate(std::size_t bytes, std::size_t alignment) override
    {
        if (alignment > __STDCPP_DEFAULT_NEW_ALIGNMENT__)
            return ::operator new(bytes, std::align_val_t{alignment});
        return ::operator new(bytes);
    }

    void do_deallocate(void* memory, std::size_t bytes, std::size_t alignment) override
    {
        if (alignment > __STDCPP_DEFAULT_NEW_ALIGNMENT__)
            ::operator delete(memory, bytes, std::align_val_t{alignment});
        else
            ::operator delete(memory, bytes);
    }

    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override { return this == &other; }
};

// Never destroyed: a container can free through the resource when the image's statics are gone.
alignas(HookedDefaultResource) std::byte s_HookedDefaultResourceStorage[sizeof(HookedDefaultResource)];

// The default is one pointer per process. The first hooked image installs its resource, a later
// image keeps it, and a default that the program set first stays.
struct HookedDefaultResourceInstall
{
    HookedDefaultResourceInstall() noexcept
    {
        if (std::pmr::get_default_resource() != std::pmr::new_delete_resource())
            return;
        std::pmr::set_default_resource(::new (static_cast<void*>(s_HookedDefaultResourceStorage)) HookedDefaultResource());
    }
};

} // namespace

// On Windows the install runs before the static objects of the image, so none of them takes the
// runtime's resource. On macOS and Linux the runtime's resource already enters the process-wide hook.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4073) // initializers put in the library initialization area
#pragma init_seg(lib)
#pragma warning(pop)
#endif

namespace
{
const HookedDefaultResourceInstall s_HookedDefaultResourceInstall;
} // namespace

#endif
