#include "AIECS/AiScriptTask/AiScriptArgumentBytes.h"

#include "AssetCore/GUID.h"
#include "Mathematics/Vector3.h"

#include <cassert>
#include <cstring>

namespace GameEngine::AIECS
{

namespace
{

template <typename T>
T Take(std::span<const uint8> bytes)
{
    T value;
    std::memcpy(&value, bytes.data(), sizeof(T));
    return value;
}

} // namespace

AiArgumentValue ReadScriptArgumentValue(AiArgumentType type, std::span<const uint8> bytes)
{
    assert(bytes.size() >= GetArgumentByteCount(type) && "ReadScriptArgumentValue: the bytes are fewer than the type's");
    switch (type)
    {
    case AiArgumentType::Number: return Take<float32>(bytes);
    case AiArgumentType::WholeNumber: return Take<uint32>(bytes);
    case AiArgumentType::Vector3:
        return Mathematics::Vector3(Take<float32>(bytes), Take<float32>(bytes.subspan(4)),
                                    Take<float32>(bytes.subspan(8)));
    case AiArgumentType::Asset: return GUID(Take<GUID::Data>(bytes));
    case AiArgumentType::Entity: return AiEntityArgument{};
    }
    return 0.0f;
}

} // namespace GameEngine::AIECS
