#pragma once

#include "AIECS/AiArgument.h"
#include "AssetCore/GUID.h"
#include "ECS/ECS.h"
#include "Mathematics/Vector3.h"
#include "Types/Types.h"

#include <cassert>
#include <cstddef>
#include <span>
#include <variant>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::AIECS
{

/// The argument values that a running task or condition reads, in the order of its registered arguments. The
/// program compile resolves them, so a read is an index and a type check.
class AiArguments
{
public:
    AiArguments() = default;
    /// `values` must stay valid while the view is in use.
    explicit AiArguments(std::span<const AiArgumentValue> values) : m_Values(values) {}

    /// The number of arguments: the number in the registration.
    size_t GetCount() const { return m_Values.size(); }
    /// The value of the Number argument at `index` in the registration.
    float32 GetNumber(size_t index) const { return Get<float32>(index); }
    /// The value of the WholeNumber argument at `index` in the registration.
    uint32 GetWholeNumber(size_t index) const { return Get<uint32>(index); }
    /// The value of the Vector3 argument at `index` in the registration.
    Mathematics::Vector3 GetVector3(size_t index) const { return Get<Mathematics::Vector3>(index); }
    /// The GUID of the asset of the Asset argument at `index` in the registration. The program compile checked that
    /// the project had the asset; load it through the asset manager.
    GUID GetAsset(size_t index) const { return Get<GUID>(index); }
    /// The entity that `agent` gives the entity parameter of the Entity argument at `index` in the registration
    /// (Components::AiEntityParameters). An invalid handle when the entity was destroyed after the program started
    /// on the agent. A condition passes each agent of its span; a task passes AiTaskContext::GetAgent.
    ECS::EntityHandle GetEntity(size_t index, const ECS::World& world, ECS::EntityHandle agent) const;

private:
    // Write the structs of the calls of script code: a bound condition (AiRegistry::TestCondition) and the rows of a
    // task (AiScriptTaskRows).
    friend class AiRegistry;
    friend struct AiScriptTaskRows;
    friend struct AiArgumentsTestAccess;

    // The size of the arguments struct of script code that holds the values (AiScriptTask/AiScriptArgumentBytes.h).
    size_t GetByteCount() const;
    // True when an argument is an Entity: the struct of each agent holds its own entity.
    bool HasEntity() const;
    // Writes the values as the fields of an arguments struct of script code, in the order of the registration, each at
    // the sum of the sizes in front of it. An Entity argument writes the Bits of GetEntity for `agent`. `out` holds
    // GetByteCount() bytes.
    void WriteBytes(std::span<uint8> out, const ECS::World& world, ECS::EntityHandle agent) const;

    template <typename T>
    const T& Get(size_t index) const
    {
        assert(index < m_Values.size() && "AiArguments: the registration has no argument at the index");
        const T* value = std::get_if<T>(&m_Values[index]);
        assert(value != nullptr && "AiArguments: the argument has another type; use the getter of its AiArgumentType");
        return *value;
    }

    std::span<const AiArgumentValue> m_Values;
};

} // namespace GameEngine::AIECS
