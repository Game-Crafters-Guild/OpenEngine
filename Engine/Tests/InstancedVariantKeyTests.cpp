// Unit tests for PipelineVariantCache::InstancedVariantKey and SharedDepthPipelineKey equality, ordering, and hashing.

#include "Engine/Rendering/PipelineVariantCache.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <algorithm>
#include <array>
#include <compare>
#include <concepts>
#include <cstdint>
#include <functional>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include <gtest/gtest.h>

namespace GameEngine::Engine::Renderer
{
struct PipelineVariantCacheTestAccess
{
    using SharedDepthKey = PipelineVariantCache::SharedDepthPipelineKey;
    using SharedDepthKeyHash = PipelineVariantCache::SharedDepthPipelineKeyHash;
};
} // namespace GameEngine::Engine::Renderer

namespace
{

using GameEngine::FastHashMap;
using GameEngine::FlatMap;
using GameEngine::Engine::Renderer::ColorDepthTest;
using GameEngine::Engine::Renderer::Material;
using GameEngine::Engine::Renderer::PipelineVariantCache;
namespace CullModeFlagBits = GameEngine::Rendering::CullModeFlagBits;
using GameEngine::Rendering::FrontFace;
using GameEngine::Rendering::MaterialKeyword;
using GameEngine::Rendering::PrimitiveTopology;
using GameEngine::Rendering::VertexAttributeFlags;

using Key = PipelineVariantCache::InstancedVariantKey;
using KeyHash = PipelineVariantCache::InstancedVariantKeyHash;

static_assert(std::is_aggregate_v<Key>);
static_assert(std::is_trivially_copyable_v<Key>);
static_assert(std::three_way_comparable<Key, std::strong_ordering>);
static_assert(std::strict_weak_order<std::less<Key>, const Key&, const Key&>);
static_assert(sizeof(void*) != 8 || sizeof(Key) == 40);

struct KeyFieldMutation
{
    std::string_view FieldName;
    Key Variant;
};

struct MaterialAddressPair
{
    std::array<uint64_t, 2> Storage{};

    const Material* First() const noexcept
    {
        return reinterpret_cast<const Material*>(&Storage[0]);
    }

    const Material* Second() const noexcept
    {
        return reinterpret_cast<const Material*>(&Storage[1]);
    }
};

Key MakeBaseKey(const Material* material) noexcept
{
    return Key{
        material,
        VertexAttributeFlags::HasPosition,
        1u,
        MaterialKeyword::Instanced,
        PrimitiveTopology::TriangleList,
        CullModeFlagBits::Back,
        FrontFace::CounterClockwise,
        false,
        false,
        ColorDepthTest::Material,
    };
}

std::array<KeyFieldMutation, 10> MakeSingleFieldMutations(const Key& baseKey, const Material* otherMaterial) noexcept
{
    Key differentMaterial = baseKey;
    differentMaterial.material = otherMaterial;

    Key differentVertexFlags = baseKey;
    differentVertexFlags.VertexFlags = VertexAttributeFlags::StandardMesh;

    Key differentSampleCount = baseKey;
    differentSampleCount.SampleCount = 4u;

    Key differentPassKeywords = baseKey;
    differentPassKeywords.PassKeywords = MaterialKeyword::Instanced | MaterialKeyword::Shadows;

    Key differentTopology = baseKey;
    differentTopology.Topology = PrimitiveTopology::TriangleStrip;

    Key differentCullMode = baseKey;
    differentCullMode.CullMode = CullModeFlagBits::None;

    Key differentWinding = baseKey;
    differentWinding.Winding = FrontFace::Clockwise;

    Key differentDepthBias = baseKey;
    differentDepthBias.DepthBiasEnable = true;

    Key differentDepthClamp = baseKey;
    differentDepthClamp.DepthClampEnable = true;

    Key differentDepthTest = baseKey;
    differentDepthTest.DepthTest = ColorDepthTest::EqualToPrepass;

    return {{
        {"material", differentMaterial},
        {"VertexFlags", differentVertexFlags},
        {"SampleCount", differentSampleCount},
        {"PassKeywords", differentPassKeywords},
        {"Topology", differentTopology},
        {"CullMode", differentCullMode},
        {"Winding", differentWinding},
        {"DepthBiasEnable", differentDepthBias},
        {"DepthClampEnable", differentDepthClamp},
        {"DepthTest", differentDepthTest},
    }};
}

TEST(InstancedVariantKeyTest, EveryFieldSeparatesEqualityOrderAndHash)
{
    const MaterialAddressPair materials{};
    const Key baseKey = MakeBaseKey(materials.First());
    const std::array<KeyFieldMutation, 10> mutations = MakeSingleFieldMutations(baseKey, materials.Second());
    const KeyHash hasher{};
    const std::less<Key> lessThan{};
    const size_t baseHash = hasher(baseKey);

    for (const KeyFieldMutation& mutation : mutations)
    {
        SCOPED_TRACE(mutation.FieldName);
        const Key& variant = mutation.Variant;

        EXPECT_NE(baseKey, variant);
        EXPECT_NE(variant, baseKey);
        EXPECT_FALSE(baseKey == variant);
        EXPECT_FALSE(variant == baseKey);

        const std::strong_ordering ordering = baseKey <=> variant;
        EXPECT_NE(ordering, std::strong_ordering::equal);
        EXPECT_EQ(variant <=> baseKey, 0 <=> ordering);

        const bool baseBeforeVariant = lessThan(baseKey, variant);
        const bool variantBeforeBase = lessThan(variant, baseKey);
        EXPECT_NE(baseBeforeVariant, variantBeforeBase);
        EXPECT_EQ(baseBeforeVariant, ordering == std::strong_ordering::less);
        EXPECT_EQ(variantBeforeBase, ordering == std::strong_ordering::greater);

        EXPECT_NE(baseHash, hasher(variant));
    }
}

TEST(InstancedVariantKeyTest, SingleFieldVariantsStayDistinctInOrderedAndHashedMaps)
{
    const MaterialAddressPair materials{};
    const Key baseKey = MakeBaseKey(materials.First());
    const std::array<KeyFieldMutation, 10> mutations = MakeSingleFieldMutations(baseKey, materials.Second());

    std::vector<Key> allKeys;
    allKeys.reserve(mutations.size() + 1u);
    allKeys.push_back(baseKey);
    for (const KeyFieldMutation& mutation : mutations)
        allKeys.push_back(mutation.Variant);

    FlatMap<Key, int> orderedMap;
    FastHashMap<Key, int, KeyHash> hashedMap;
    for (size_t index = 0; index < allKeys.size(); ++index)
    {
        const int token = static_cast<int>(index) + 1;
        orderedMap.InsertOrAssign(allKeys[index], token);
        hashedMap.insert_or_assign(allKeys[index], token);
    }

    ASSERT_EQ(orderedMap.Size(), allKeys.size());
    ASSERT_EQ(hashedMap.size(), allKeys.size());
    for (size_t index = 0; index < allKeys.size(); ++index)
    {
        const int expectedToken = static_cast<int>(index) + 1;
        const int* orderedValue = orderedMap.Find(allKeys[index]);
        ASSERT_NE(orderedValue, nullptr);
        EXPECT_EQ(*orderedValue, expectedToken);

        const auto hashedIterator = hashedMap.find(allKeys[index]);
        ASSERT_NE(hashedIterator, hashedMap.end());
        EXPECT_EQ(hashedIterator->second, expectedToken);
    }

    std::vector<Key> sortedKeys = allKeys;
    std::sort(sortedKeys.begin(), sortedKeys.end());
    for (size_t leftIndex = 0; leftIndex < sortedKeys.size(); ++leftIndex)
    {
        EXPECT_EQ(sortedKeys[leftIndex], sortedKeys[leftIndex]);
        EXPECT_EQ(sortedKeys[leftIndex] <=> sortedKeys[leftIndex], std::strong_ordering::equal);
        EXPECT_FALSE(sortedKeys[leftIndex] < sortedKeys[leftIndex]);

        for (size_t rightIndex = leftIndex + 1u; rightIndex < sortedKeys.size(); ++rightIndex)
        {
            EXPECT_LT(sortedKeys[leftIndex], sortedKeys[rightIndex]);
            EXPECT_FALSE(sortedKeys[rightIndex] < sortedKeys[leftIndex]);
            EXPECT_NE(sortedKeys[leftIndex], sortedKeys[rightIndex]);
        }
    }
}

TEST(InstancedVariantKeyTest, IdenticalKeysCompareEqualOrderEqualAndHashIdentically)
{
    const MaterialAddressPair materials{};
    const Key implicitDefaults{
        materials.First(),
        VertexAttributeFlags::HasPosition,
        1u,
        MaterialKeyword::Instanced,
    };
    const Key explicitDefaults = MakeBaseKey(materials.First());
    const KeyHash hasher{};

    EXPECT_EQ(implicitDefaults, explicitDefaults);
    EXPECT_EQ(implicitDefaults <=> explicitDefaults, std::strong_ordering::equal);
    EXPECT_FALSE(implicitDefaults < explicitDefaults);
    EXPECT_FALSE(explicitDefaults < implicitDefaults);
    EXPECT_EQ(hasher(implicitDefaults), hasher(explicitDefaults));
}

using SharedDepthKey = GameEngine::Engine::Renderer::PipelineVariantCacheTestAccess::SharedDepthKey;
using SharedDepthKeyHash = GameEngine::Engine::Renderer::PipelineVariantCacheTestAccess::SharedDepthKeyHash;

static_assert(std::is_aggregate_v<SharedDepthKey>);
static_assert(std::is_trivially_copyable_v<SharedDepthKey>);
static_assert(std::equality_comparable<SharedDepthKey>);

struct SharedDepthKeyFieldMutation
{
    std::string_view FieldName;
    SharedDepthKey Variant;
};

SharedDepthKey MakeBaseSharedDepthKey() noexcept
{
    return SharedDepthKey{
        VertexAttributeFlags::HasPosition,
        PrimitiveTopology::TriangleList,
        CullModeFlagBits::Back,
        false,
        false,
        FrontFace::CounterClockwise,
    };
}

std::array<SharedDepthKeyFieldMutation, 6> MakeSingleFieldSharedDepthMutations(const SharedDepthKey& baseKey) noexcept
{
    SharedDepthKey differentVertexFlags = baseKey;
    differentVertexFlags.VertexFlags = VertexAttributeFlags::StandardMesh;

    SharedDepthKey differentTopology = baseKey;
    differentTopology.Topology = PrimitiveTopology::TriangleStrip;

    SharedDepthKey differentCullMode = baseKey;
    differentCullMode.CullMode = CullModeFlagBits::None;

    SharedDepthKey differentDepthBias = baseKey;
    differentDepthBias.DepthBiasEnable = true;

    SharedDepthKey differentDepthClamp = baseKey;
    differentDepthClamp.DepthClampEnable = true;

    SharedDepthKey differentWinding = baseKey;
    differentWinding.Winding = FrontFace::Clockwise;

    return {{
        {"VertexFlags", differentVertexFlags},
        {"Topology", differentTopology},
        {"CullMode", differentCullMode},
        {"DepthBiasEnable", differentDepthBias},
        {"DepthClampEnable", differentDepthClamp},
        {"Winding", differentWinding},
    }};
}

TEST(SharedDepthPipelineKeyTest, EveryFieldSeparatesEqualityAndHash)
{
    const SharedDepthKey baseKey = MakeBaseSharedDepthKey();
    const std::array<SharedDepthKeyFieldMutation, 6> mutations = MakeSingleFieldSharedDepthMutations(baseKey);
    const SharedDepthKeyHash hasher{};
    const size_t baseHash = hasher(baseKey);

    for (const SharedDepthKeyFieldMutation& mutation : mutations)
    {
        SCOPED_TRACE(mutation.FieldName);
        const SharedDepthKey& variant = mutation.Variant;

        EXPECT_NE(baseKey, variant);
        EXPECT_NE(variant, baseKey);
        EXPECT_FALSE(baseKey == variant);
        EXPECT_FALSE(variant == baseKey);
        EXPECT_NE(baseHash, hasher(variant));
    }
}

TEST(SharedDepthPipelineKeyTest, SingleFieldVariantsStayDistinctInHashedMaps)
{
    const SharedDepthKey baseKey = MakeBaseSharedDepthKey();
    const std::array<SharedDepthKeyFieldMutation, 6> mutations = MakeSingleFieldSharedDepthMutations(baseKey);

    std::vector<SharedDepthKey> allKeys;
    allKeys.reserve(mutations.size() + 1u);
    allKeys.push_back(baseKey);
    for (const SharedDepthKeyFieldMutation& mutation : mutations)
        allKeys.push_back(mutation.Variant);

    std::unordered_map<SharedDepthKey, int, SharedDepthKeyHash> unorderedMap;
    FastHashMap<SharedDepthKey, int, SharedDepthKeyHash> fastHashMap;
    for (size_t index = 0; index < allKeys.size(); ++index)
    {
        const int token = static_cast<int>(index) + 1;
        unorderedMap.insert_or_assign(allKeys[index], token);
        fastHashMap.insert_or_assign(allKeys[index], token);
    }

    ASSERT_EQ(unorderedMap.size(), allKeys.size());
    ASSERT_EQ(fastHashMap.size(), allKeys.size());
    for (size_t index = 0; index < allKeys.size(); ++index)
    {
        const int expectedToken = static_cast<int>(index) + 1;
        const auto unorderedIterator = unorderedMap.find(allKeys[index]);
        ASSERT_NE(unorderedIterator, unorderedMap.end());
        EXPECT_EQ(unorderedIterator->second, expectedToken);

        const auto fastIterator = fastHashMap.find(allKeys[index]);
        ASSERT_NE(fastIterator, fastHashMap.end());
        EXPECT_EQ(fastIterator->second, expectedToken);
    }
}

TEST(SharedDepthPipelineKeyTest, IdenticalKeysCompareEqualAndHashIdentically)
{
    const SharedDepthKey implicitDefaults{
        VertexAttributeFlags::HasPosition,
        PrimitiveTopology::TriangleList,
        CullModeFlagBits::Back,
        false,
    };
    const SharedDepthKey explicitDefaults = MakeBaseSharedDepthKey();
    const SharedDepthKeyHash hasher{};

    EXPECT_EQ(implicitDefaults, explicitDefaults);
    EXPECT_EQ(hasher(implicitDefaults), hasher(explicitDefaults));
}

} // namespace
