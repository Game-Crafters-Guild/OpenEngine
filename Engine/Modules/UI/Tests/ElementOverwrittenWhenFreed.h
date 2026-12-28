#pragma once

// An element for a test of code that must not read it after its destruction. The release fills its storage and
// the storage stays mapped until the process ends, so a stale pointer reads the same non-null garbage in every
// run. On the heap a stale read finds what the allocator left there, and the test fails only now and then.

#include <cstddef>
#include <cstring>
#include <memory>
#include <vector>

namespace GameEngine::UITesting
{

template <typename Element>
class OverwrittenWhenFreed final : public Element
{
  public:
    static_assert(alignof(Element) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__);
    using Element::Element;

    static void* operator new(std::size_t size)
    {
        static std::vector<std::unique_ptr<std::byte[]>> storages;
        return storages.emplace_back(std::make_unique<std::byte[]>(size)).get();
    }

    static void operator delete(void* storage, std::size_t size)
    {
        constexpr int kFreedByte = 0xDD;
        std::memset(storage, kFreedByte, size);
    }
};

} // namespace GameEngine::UITesting
