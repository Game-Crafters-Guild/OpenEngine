// DDGISkinnedGeometryDetail.h
// Private helpers shared between DDGISkinnedGeometry.cpp and its tests.
// Not part of the public Engine API.
#pragma once

#include "Rendering/Core/Device.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>

namespace GameEngine::Engine::Renderer
{

// Returns the first required set-0 binding absent from `meta` or declared with
// the wrong descriptor type, or std::nullopt when all 8 ddgi_skin_positions
// bindings are present with their expected buffer kinds.
inline std::optional<std::string_view> FindMissingSkinBinding(const Rendering::ShaderMeta& meta)
{
    struct RequiredSkinBinding
    {
        std::string_view Name;
        Rendering::DescriptorType Type;
    };

    constexpr std::array<RequiredSkinBinding, 8> kRequiredBindings = {{
        {"SkinParams", Rendering::DescriptorType::UniformBuffer},
        {"CoreVertices", Rendering::DescriptorType::StorageBuffer},
        {"JointsStream", Rendering::DescriptorType::StorageBuffer},
        {"WeightsStream", Rendering::DescriptorType::StorageBuffer},
        {"Joints1Stream", Rendering::DescriptorType::StorageBuffer},
        {"Weights1Stream", Rendering::DescriptorType::StorageBuffer},
        {"BonePaletteAtlas", Rendering::DescriptorType::StorageBuffer},
        {"SkinnedPositions", Rendering::DescriptorType::StorageBuffer},
    }};

    for (const RequiredSkinBinding& required : kRequiredBindings)
    {
        uint32_t binding = 0u;
        Rendering::DescriptorType type = Rendering::DescriptorType::UniformBuffer;
        if (!Rendering::TryGetSet0BindingByName(meta, required.Name, binding, type) ||
            type != required.Type)
        {
            return required.Name;
        }
    }
    return std::nullopt;
}

}  // namespace GameEngine::Engine::Renderer
