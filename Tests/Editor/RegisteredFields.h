#pragma once

#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/ECS.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <span>

namespace GameEngine::RegisteredFieldTests
{

// Expects each field that the component field registry lists for T to hold the value it has in `wanted`, and names
// each field that does not. A type with no registered fields fails, so the check cannot pass with nothing to compare.
template <class T>
void ExpectEveryRegisteredFieldEquals(const T& component, const T& wanted)
{
    const ECS::ComponentTypeId typeId = ECS::GetComponentTypeId<T>();
    const std::span<const ECS::FieldInfo> fields = ECS::ComponentFieldRegistry::Get(typeId);
    ASSERT_FALSE(fields.empty()) << ECS::ComponentFieldRegistry::GetCanonicalName(typeId)
                                 << " has no registered fields";
    const auto* actual = reinterpret_cast<const std::uint8_t*>(&component);
    const auto* expected = reinterpret_cast<const std::uint8_t*>(&wanted);
    for (const ECS::FieldInfo& field : fields)
    {
        ASSERT_LE(field.Offset + field.Size, sizeof(T)) << field.Name << " lies outside the component";
        EXPECT_EQ(std::memcmp(actual + field.Offset, expected + field.Offset, field.Size), 0)
            << ECS::ComponentFieldRegistry::GetCanonicalName(typeId) << "." << field.Name
            << " differs";
    }
}

template <class T>
void ExpectEveryRegisteredFieldAtDefault(const T& component)
{
    SCOPED_TRACE("against the component defaults");
    ExpectEveryRegisteredFieldEquals(component, T{});
}

} // namespace GameEngine::RegisteredFieldTests
