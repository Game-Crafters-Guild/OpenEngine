#pragma once

#include "ECS/Component/ComponentTypeName.h"
#include "JobSystem/TaskHandle.h"
#include "JobSystem/TaskTypes.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Types.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <cassert>
#include <array>
#include <atomic>
#include <bit>
#include <compare>
#include <concepts>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <shared_mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef ECS_SIMD_ENABLED
#ifdef ECS_SIMD_ARM64
#include <arm_neon.h>
#elif defined(ECS_SIMD_X64)
#include <immintrin.h>
#endif
#endif

namespace GameEngine
{

// Use fully qualified JobSystem types to avoid conflicts

namespace ECS
{

// Forward declarations
class World;
class Archetype;
template <typename T>
class ComponentHandle;

// Concepts for component validation
template <typename T>
concept Component = std::is_trivially_copyable_v<T> &&
                    std::is_standard_layout_v<T> &&
                    !std::is_pointer_v<T>;

template <typename T>
concept System = requires(T t) {
    { t.update(std::declval<World&>(), 0.0f) } -> std::same_as<void>;
};

// Type aliases
//
// ComponentTypeId is the consteval FNV-1a hash of the normalized type name
// (see ComponentTypeName.h). Explicit uint64_t — must not narrow to size_t,
// which is 32-bit on some ARM targets.
using ComponentTypeId = std::uint64_t;
using EntityVersion = uint32;
using EntityIndex = uint32;

// Constants
inline constexpr std::size_t kChunkSize = 16 * 1024; // 16KB chunks for cache efficiency
inline constexpr std::size_t kCacheLineSize = 64;
// A slot issues the versions 1 to kMaxEntityVersion; version 0 means the slot issued no handle.
// After its last version the slot retires and never returns to the free list, so a version never
// wraps. The slot record keeps bit 31 of its version word for `alive`, so a version has 31 bits.
inline constexpr EntityVersion kMaxEntityVersion = 0x7FFF'FFFFu;
// The most entities a world holds: the indices 0 to kMaxEntities - 1. The all-ones index is never
// issued: the spatial grid's filter and the hierarchy's root row use all ones for "no entity".
// A create past this limit returns an invalid handle.
inline constexpr std::size_t kMaxEntities = 0xFFFF'FFFFu;
// The slot record holds a chunk index in kChunkIndexBits bits: 524,288 chunks of 16 KB, 8 GiB of rows in
// one archetype. It holds a row in kIndexInChunkBits bits: a 16 KB chunk holds at most 2,046 rows.
inline constexpr uint32 kChunkIndexBits = 19;
inline constexpr uint32 kIndexInChunkBits = 11;

// Two-level entity location within an ArchetypeTable.
// ChunkIndex identifies the 16KB chunk; IndexInChunk is the slot within it.
struct EntityLocation
{
    uint32_t ChunkIndex = 0;
    uint32_t IndexInChunk = 0;
};


// Reference to an entity of a world: the slot index and the version of the slot that issued it.
// A raw number is not a handle: Bits() and FromBits() are the only ways across an interface.
struct EntityHandle
{
    EntityIndex Index = 0;     // The slot in the world's entity table.
    EntityVersion Version = 0; // 0 names no entity. A slot issues 1 to kMaxEntityVersion.

    // No slot issues version 0, so a handle with version 0 names no entity. EntityHandle{} is all bits
    // zero, so zeroed memory names no entity.
    constexpr EntityHandle() = default;
    constexpr EntityHandle(EntityIndex index, EntityVersion version) : Index(index), Version(version) {}

    /// The handle as one 64-bit value, for an interface, a hash or a sort key: the index in the low
    /// 32 bits, the version in the high 32 bits. The order of the values is the order of the handles.
    constexpr uint64 Bits() const
    {
        return std::bit_cast<uint64>(*this);
    }

    /// The handle whose Bits() is `bits`, for a value that comes back from an interface. The result is
    /// not checked against a world: World::IsValid tells whether the entity is alive.
    static constexpr EntityHandle FromBits(uint64 bits)
    {
        return std::bit_cast<EntityHandle>(bits);
    }

    /// The text form "index:version", for example "5123:1". Logs, tools and saved references use it.
    std::string ToString() const;

    /// Reads only the text that ToString() writes: decimal parts with no sign, space or leading zero,
    /// an index under kMaxEntities and a version up to kMaxEntityVersion. Refuses version 0 with an index
    /// other than 0; "0:0" is EntityHandle{}.
    static std::optional<EntityHandle> Parse(std::string_view text);

    // True when the version is not 0.
    constexpr bool IsValid() const
    {
        return Version != 0;
    }
    constexpr explicit operator bool() const
    {
        return IsValid();
    }

    friend constexpr bool operator==(EntityHandle a, EntityHandle b)
    {
        return a.Bits() == b.Bits();
    }
    friend constexpr auto operator<=>(EntityHandle a, EntityHandle b)
    {
        return a.Bits() <=> b.Bits();
    }
};
static_assert(sizeof(EntityHandle) == 8 && alignof(EntityHandle) == 4,
    "EntityHandle is two 32-bit words: a component of a handle and a uint32 stays 12 bytes");
static_assert(std::endian::native == std::endian::little, "EntityHandle::Bits() reads the index in the low bits");

// Hash support for EntityHandle. SplitMix64 avalanches all 64 handle bits, so flat hash tables
// skip an extra mix pass.
struct EntityHandleHash
{
    using is_avalanching = void;

    std::size_t operator()(const EntityHandle& handle) const
    {
        return static_cast<std::size_t>(Hashing::SplitMix64(handle.Bits()));
    }
};

/// Identifies one run of entity handles in one world (`WorldId` and handle `Epoch`).
/// Within one run no EntityHandle is issued twice; World::Clear, world destruction, or restoring
/// a snapshot from an earlier run ends the run, while an in-place snapshot restore keeps it.
struct EntityHandleRun
{
    uint64 WorldId = 0; // World::GetWorldId; 0 names no world.
    uint64 Epoch = 0;   // World::GetEntityHandleEpoch within that world.

    /// True when this run names a world (`WorldId` is non-zero).
    constexpr bool IsValid() const
    {
        return WorldId != 0;
    }

    constexpr bool operator==(const EntityHandleRun&) const = default;
};

// Forward declaration so Command::addComponent can call GetComponentTypeId<T>().
// Definition is below — consteval, returns the 64-bit FNV-1a hash of the normalized type name.
template <Component T>
consteval ComponentTypeId GetComponentTypeId();

// Small-buffer-optimized storage for command component data.
// Avoids heap allocation for components <= kInlineCapacity bytes (covers ~99% of components).
class CommandData
{
    static constexpr size_t kInlineCapacity = 64;

    alignas(16) std::byte m_Inline[kInlineCapacity];
    std::byte* m_Heap = nullptr;
    uint32_t m_Size = 0;

  public:
    CommandData() = default;
    ~CommandData() { delete[] m_Heap; }

    CommandData(CommandData&& other) noexcept
        : m_Heap(other.m_Heap), m_Size(other.m_Size)
    {
        if (other.m_Heap)
        {
            other.m_Heap = nullptr;
        }
        else
        {
            std::memcpy(m_Inline, other.m_Inline, other.m_Size);
        }
        other.m_Size = 0;
    }

    CommandData& operator=(CommandData&& other) noexcept
    {
        if (this != &other)
        {
            delete[] m_Heap;
            m_Heap = other.m_Heap;
            m_Size = other.m_Size;
            if (other.m_Heap)
            {
                other.m_Heap = nullptr;
            }
            else
            {
                std::memcpy(m_Inline, other.m_Inline, other.m_Size);
            }
            other.m_Size = 0;
        }
        return *this;
    }

    CommandData(const CommandData&) = delete;
    CommandData& operator=(const CommandData&) = delete;

    void Assign(const void* data, size_t size)
    {
        delete[] m_Heap;
        m_Heap = nullptr;
        m_Size = static_cast<uint32_t>(size);
        if (size <= kInlineCapacity)
        {
            std::memcpy(m_Inline, data, size);
        }
        else
        {
            m_Heap = new std::byte[size];
            std::memcpy(m_Heap, data, size);
        }
    }

    const std::byte* Data() const { return m_Heap ? m_Heap : m_Inline; }
    size_t Size() const { return m_Size; }
    bool Empty() const { return m_Size == 0; }
};

// Command types for deferred operations
struct Command
{
    enum Type
    {
        CREATE_ENTITY,
        DESTROY_ENTITY,
        ADD_COMPONENT,
        REMOVE_COMPONENT,
        SET_COMPONENT,
        // World::SetEntityEnabledImmediate at flush: the same single move as an
        // immediate switch, so a queued switch keeps the derived tag exactly
        // where an immediate one would (see SetEntityEnabledImmediate).
        SET_ENTITY_ENABLED,
        // World::SetComponentBytesFromScriptImmediate at flush: a script's write merges with
        // the component's value at that point, not at the time it was queued.
        SET_COMPONENT_FROM_SCRIPT
    };

    // The order leaves no padding before the 16-aligned componentData: 112 bytes.
    Type type;
    bool entityEnabled = false; // SET_ENTITY_ENABLED only
    EntityHandle entity;
    CommandData componentData;
    ComponentTypeId componentType = 0;

    template <Component T>
    static Command addComponent(EntityHandle entity, const T& component)
    {
        Command cmd;
        cmd.type = ADD_COMPONENT;
        cmd.entity = entity;
        cmd.componentType = GetComponentTypeId<T>();
        cmd.componentData.Assign(&component, sizeof(T));
        return cmd;
    }
};
static_assert(sizeof(Command) == 112, "a deferred command keeps its field order: no padding before componentData");

template <Component T>
consteval ComponentTypeId GetComponentTypeId()
{
    // Compile-time 64-bit FNV-1a of the normalized type name. Cross-DLL and
    // cross-platform stable by construction (no allocator, no shared state).
    // MSVC, clang-cl and clang agree on the normalized name byte-for-byte;
    // Tests/ECS/ComponentTypeNameTest.cpp pins that equality.
    return ComponentTypeHash<T>();
}

// Archetype signature: sorted ascending list of component IDs. Sole signature
// type after Phase 1b — the pre-existing DenseSignature bitset was capped at
// 1024 IDs and is replaced by an alias to this class (below) so that 64-bit
// consteval hashes can flow through unchanged.
class ComponentSignature
{
  private:
    std::vector<ComponentTypeId> components;
    mutable std::size_t cachedHash = 0;

  public:
    void Add(ComponentTypeId id)
    {
        // Sorted insert; skip if already present.
        auto it = std::lower_bound(components.begin(), components.end(), id);
        if (it == components.end() || *it != id)
        {
            components.insert(it, id);
            cachedHash = 0;
        }
    }

    void Remove(ComponentTypeId id)
    {
        auto it = std::lower_bound(components.begin(), components.end(), id);
        if (it != components.end() && *it == id)
        {
            components.erase(it);
            cachedHash = 0;
        }
    }

    void Clear()
    {
        components.clear();
        cachedHash = 0;
    }

    bool Contains(ComponentTypeId id) const
    {
        return std::binary_search(components.begin(), components.end(), id);
    }

    // True iff every component in `required` is also in this signature.
    // Sorted-merge two-pointer: O(N + M).
    bool ContainsAll(const ComponentSignature& required) const
    {
        auto a = components.begin();
        const auto aEnd = components.end();
        for (auto id : required.components)
        {
            while (a != aEnd && *a < id) ++a;
            if (a == aEnd || *a != id) return false;
        }
        return true;
    }

    // True iff this signature and `other` share at least one component.
    // Sorted-merge two-pointer: O(N + M).
    bool Intersects(const ComponentSignature& other) const
    {
        auto a = components.begin();
        auto b = other.components.begin();
        const auto aEnd = components.end();
        const auto bEnd = other.components.end();
        while (a != aEnd && b != bEnd)
        {
            if (*a == *b) return true;
            if (*a < *b) ++a;
            else ++b;
        }
        return false;
    }

    // Add every component in `other` to this signature. Idempotent per id.
    void UnionInPlace(const ComponentSignature& other)
    {
        for (auto id : other.components) Add(id);
    }

    std::size_t Hash() const
    {
        if (cachedHash == 0)
        {
            for (auto id : components)
            {
                cachedHash ^= id + 0x9e3779b9 + (cachedHash << 6) + (cachedHash >> 2);
            }
            if (cachedHash == 0) cachedHash = 1; // reserve 0 as "uncached" sentinel
        }
        return cachedHash;
    }

    bool operator==(const ComponentSignature& other) const
    {
        return components == other.components;
    }

    bool operator!=(const ComponentSignature& other) const
    {
        return components != other.components;
    }

    const std::vector<ComponentTypeId>& GetComponents() const
    {
        return components;
    }
};

// Pre-Phase-1b code used a fixed-size 1024-bit `DenseSignature` bitset for fast
// archetype matching. That worked for allocator-assigned small IDs but cannot
// hold 64-bit consteval hashes. We retain the name as an alias to keep typed
// scheduler and hook members (`JobDesc::ReadSet`, `m_AddHookSignature`, etc.)
// and the few remaining non-renamed `DenseSignature` locals readable; new code
// should prefer `ComponentSignature` directly.
using DenseSignature = ComponentSignature;

struct ComponentSignatureHash
{
    std::size_t operator()(const ComponentSignature& sig) const
    {
        return sig.Hash();
    }
};

namespace Detail
{
template <Component... Cs>
ComponentSignature BuildSignature()
{
    ComponentSignature signature;
    (signature.Add(GetComponentTypeId<Cs>()), ...);
    // Hash() caches lazily in a mutable member. Computing it here, while the shared static is
    // built, leaves the query threads that key the World's match cache on it only reading it.
    signature.Hash();
    return signature;
}
} // namespace Detail

// The sorted id set of a component pack, built once per instantiation and
// shared by every caller that names that pack. A pack is fixed at compile time,
// so its signature is a constant: a caller holds a reference to this one instead
// of filling a fresh ComponentSignature and paying its vector growth.
template <Component... Cs>
const ComponentSignature& SignatureOf()
{
    static const ComponentSignature signature = Detail::BuildSignature<Cs...>();
    return signature;
}

// The archetype match a query resolves to. Every member points at a signature
// owned elsewhere — the per-instantiation constants a Query<Ts...> holds, or
// the shared SignatureOf<> of a filter's type pack — so building one allocates
// nothing. A null member is no filter at all.
struct ArchetypeFilter
{
    // Components an archetype must have (Read<>/Write<> parameters).
    const ComponentSignature* Required = nullptr;
    // With<>: further components an archetype must have.
    const ComponentSignature* Include = nullptr;
    // Without<>: components an archetype must not have.
    const ComponentSignature* Exclude = nullptr;
    // The enable-state tags that take an archetype out of this query: the two
    // entity-activity tags plus ComponentDisabled<T> per required T. Null when
    // the query opted in with IncludeDisabled().
    const ComponentSignature* DisabledExclude = nullptr;
    // IncludeDisabled<T...>(): the ComponentDisabled<T> ids of the types the
    // query opted back in. Entity activity is never in here, so a per-type
    // opt-in still skips inactive entities.
    const ComponentSignature* DisabledInclude = nullptr;

    // True if an archetype with `signature` belongs to the query: it contains all
    // of Required and Include, shares no component with Exclude, and carries none
    // of DisabledExclude except the tags DisabledInclude names back in.
    bool Matches(const ComponentSignature& signature) const
    {
        if (Required != nullptr && !signature.ContainsAll(*Required))
            return false;
        if (Include != nullptr && !signature.ContainsAll(*Include))
            return false;
        if (Exclude != nullptr && signature.Intersects(*Exclude))
            return false;
        return !CarriesExcludedEnableStateTag(signature);
    }

  private:
    // The enable-state half of the match. The common shape — exclude by default,
    // nothing opted back in — is one Intersects against a signature the query
    // instantiation owns; the per-type opt-in walks the (tiny) exclude set so an
    // opted-in tag stops rejecting while entity activity still does.
    bool CarriesExcludedEnableStateTag(const ComponentSignature& signature) const
    {
        if (DisabledExclude == nullptr)
            return false;
        if (DisabledInclude == nullptr)
            return signature.Intersects(*DisabledExclude);
        for (ComponentTypeId id : DisabledExclude->GetComponents())
        {
            if (signature.Contains(id) && !DisabledInclude->Contains(id))
                return true;
        }
        return false;
    }
};

// A slot of the world's entity table: the entity's archetype, its version and `alive`, and its
// {chunkIndex, indexInChunk} inside the archetype's colocated ArchetypeTable.
// The read rule: a reader without the world mutex (World::IsValid) reads the version word only.
// Create, destroy, revive and the snapshot restore write that word; a move writes the location word.
struct EntityMetadata
{
    static constexpr uint32 kAliveBit = 1u << 31;

    Archetype* archetype = nullptr;
    // The version in bits 0 to 30 and `alive` in bit 31.
    uint32 versionAndAlive = 0;
    // The location and the free-list flag. Read and written under the world mutex only. The fields
    // have one type: a bool bit field starts a new storage unit under MSVC.
    uint32 chunkIndex : kChunkIndexBits = 0;
    uint32 indexInChunk : kIndexInChunkBits = 0;
    uint32 onFreeList : 1 = 0; // The index is in World's free list.
    uint32 : 1;

    EntityVersion GetVersion() const { return versionAndAlive & ~kAliveBit; }
    bool IsAlive() const { return (versionAndAlive & kAliveBit) != 0; }
    // Writes the version and `alive` in one store of the version word.
    void SetVersion(EntityVersion version, bool alive) { versionAndAlive = version | (alive ? kAliveBit : 0u); }
    void SetAlive(bool alive) { SetVersion(GetVersion(), alive); }
    // True when `entity` names the live entity of this slot. One load of the version word, so a reader
    // without the world mutex sees one state. A Version with bit 31 set names no entity: the compare of
    // the low 31 bits alone would accept it.
    bool Holds(EntityHandle entity) const
    {
        const uint32 word = versionAndAlive;
        return (word & kAliveBit) != 0 && (word & ~kAliveBit) == entity.Version;
    }

    EntityLocation GetLocation() const { return {chunkIndex, indexInChunk}; }
    void SetLocation(const EntityLocation& loc)
    {
        assert(loc.ChunkIndex < (1u << kChunkIndexBits) && "ChunkIndex overflow: the archetype is past its chunk limit");
        assert(loc.IndexInChunk < (1u << kIndexInChunkBits) && "IndexInChunk overflow: the row field holds 2,048 rows");
        chunkIndex = loc.ChunkIndex;
        indexInChunk = loc.IndexInChunk;
    }
};
// A pointer and two 32-bit words: 16 bytes on 64-bit, 12 on wasm32.
static_assert(sizeof(EntityMetadata) == sizeof(Archetype*) + 8, "EntityMetadata must stay pointer + 8 bytes");
static_assert(kChunkSize / sizeof(EntityHandle) <= (1u << kIndexInChunkBits),
              "a row of the handle alone must fit the row field of the slot record");


} // namespace ECS
} // namespace GameEngine
