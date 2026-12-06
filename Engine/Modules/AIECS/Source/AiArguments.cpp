#include "AIECS/AiArguments.h"

#include "AIECS/AiScriptTask/AiScriptArgumentBytes.h"
#include "AIECS/Components/AiEntityParameters.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"

#include <algorithm>
#include <cstring>

namespace GameEngine::AIECS
{

namespace
{

// Copies the bytes of `value` to the front of `out` and returns the bytes after them.
template <typename T>
std::span<uint8> Put(std::span<uint8> out, const T& value)
{
    std::memcpy(out.data(), &value, sizeof(T));
    return out.subspan(sizeof(T));
}

} // namespace

ECS::EntityHandle AiArguments::GetEntity(size_t index, const ECS::World& world, ECS::EntityHandle agent) const
{
    const Components::AiEntityParameters* parameters = world.GetComponent<Components::AiEntityParameters>(agent);
    const ECS::EntityHandle* entity =
        parameters != nullptr ? parameters->Find(Get<AiEntityArgument>(index).Parameter) : nullptr;
    return entity != nullptr && world.IsValid(*entity) ? *entity : ECS::EntityHandle{};
}

size_t AiArguments::GetByteCount() const
{
    size_t count = 0;
    for (const AiArgumentValue& value : m_Values)
        count += GetArgumentByteCount(static_cast<AiArgumentType>(value.index()));
    return count;
}

bool AiArguments::HasEntity() const
{
    return std::any_of(m_Values.begin(), m_Values.end(), [](const AiArgumentValue& value)
                       { return std::holds_alternative<AiEntityArgument>(value); });
}

void AiArguments::WriteBytes(std::span<uint8> out, const ECS::World& world, ECS::EntityHandle agent) const
{
    assert(out.size() >= GetByteCount() && "AiArguments::WriteBytes: the struct is smaller than its arguments");
    for (size_t index = 0; index < m_Values.size(); ++index)
    {
        const AiArgumentValue& value = m_Values[index];
        switch (static_cast<AiArgumentType>(value.index()))
        {
        case AiArgumentType::Number: out = Put(out, *std::get_if<float32>(&value)); break;
        case AiArgumentType::WholeNumber: out = Put(out, *std::get_if<uint32>(&value)); break;
        case AiArgumentType::Vector3:
        {
            const Mathematics::Vector3& vector = *std::get_if<Mathematics::Vector3>(&value);
            out = Put(Put(Put(out, vector.x), vector.y), vector.z);
            break;
        }
        case AiArgumentType::Asset: out = Put(out, std::get_if<GUID>(&value)->GetData()); break;
        case AiArgumentType::Entity: out = Put(out, GetEntity(index, world, agent).Bits()); break;
        }
    }
}

} // namespace GameEngine::AIECS
