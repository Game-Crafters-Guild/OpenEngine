#include "Memory/ProcessLifetimeName.h"

#include "Memory/TrackedBytes.h"
#include "Types/StringHash.h"
#include "Types/Types.h"

#include <cstddef>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>

namespace GameEngine::Memory
{

namespace
{

// Every copy, keyed by its own text. The map moves its entries, but each buffer stays where it was made.
struct NamePool
{
    std::mutex Mutex;
    FastHashMap<std::string_view, std::unique_ptr<char[]>, StringHash, std::equal_to<>> Names;
    TrackedBytes Bytes{"Memory.ProcessLifetimeText", Residency::Cpu}; // the texts, without the entries of the map
};

NamePool& GetNamePool()
{
    // Never destroyed: an object in a static of another module reads its text during static destruction.
    static NamePool* const pool = new NamePool();
    return *pool;
}

} // namespace

const char* ProcessLifetimeName(std::string_view name)
{
    NamePool& pool = GetNamePool();
    const std::scoped_lock lock(pool.Mutex);
    if (const auto found = pool.Names.find(name); found != pool.Names.end())
        return found->second.get();
    const std::size_t byteCount = name.size() + 1;
    auto copy = std::make_unique<char[]>(byteCount);
    if (!name.empty())
        std::memcpy(copy.get(), name.data(), name.size());
    copy[name.size()] = '\0';
    const char* stable = copy.get();
    pool.Names.emplace(std::string_view(stable, name.size()), std::move(copy));
    pool.Bytes.Add(byteCount);
    return stable;
}

} // namespace GameEngine::Memory
