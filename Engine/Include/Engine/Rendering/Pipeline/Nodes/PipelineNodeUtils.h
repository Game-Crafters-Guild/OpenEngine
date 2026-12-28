#pragma once

#include <algorithm>
#include <cstdint>
#include <ranges>
#include <span>
#include <string>
#include <string_view>

#include "Logger/Logger.h"
#include "Rendering/Core/Device.h"
#include "Types/FlatMap.h"
#include "Types/InlineVector.h"
#include "Types/StringUtils.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"

namespace GameEngine::Engine::Renderer::Pipeline::Nodes::Detail
{
// The reflected name of a set-0 binding, or "binding#N" when reflection has none.
inline std::string Set0BindingName(const GameEngine::Rendering::ShaderMeta& meta, uint32_t binding)
{
    for (const auto& setMeta : meta.Sets)
    {
        if (setMeta.Set != 0)
            continue;
        for (const auto& bindingMeta : setMeta.Bindings)
        {
            if (bindingMeta.Binding == binding && !bindingMeta.Name.empty())
                return bindingMeta.Name;
        }
        break;
    }
    return "binding#" + std::to_string(binding);
}

// The set-0 binding named `name` in the shader's reflection, or null.
inline const GameEngine::Rendering::DescriptorBindingMeta* FindSet0Binding(const GameEngine::Rendering::ShaderMeta& meta,
                                                                           std::string_view name)
{
    for (const auto& set : meta.Sets)
    {
        if (set.Set != 0)
            continue;
        for (const auto& binding : set.Bindings)
        {
            if (binding.Name == name)
                return &binding;
        }
    }
    return nullptr;
}

// True when the shader declares the binding multisampled (a sampler2DMS). An absent binding or one without image
// information reads as one-sample.
inline bool IsMultisampledBinding(const GameEngine::Rendering::ShaderMeta* meta, std::string_view name)
{
    const GameEngine::Rendering::DescriptorBindingMeta* binding = meta ? FindSet0Binding(*meta, name) : nullptr;
    return binding && binding->Image && binding->Image->Multisample;
}

// A sampled input must match its binding's sample class: a multisampled image binds to a sampler2DMS and a
// one-sample image to a sampler2D, else the read is undefined. Returns true when the node must decline its stage:
// the input is read (not written) and its sample class differs from the binding's. Warns once per node through
// `logged`; `skipped` says what the node leaves in place of the stage.
inline bool DeclinesSampledInputOfOtherSampleClass(uint32_t sampleCount, bool bindingIsMultisampled, bool isWrite,
                                                   bool& logged, std::string_view nodeType, std::string_view nodeId,
                                                   std::string_view inputName, std::string_view skipped)
{
    const bool inputIsMultisampled = sampleCount > 1;
    if (isWrite || inputIsMultisampled == bindingIsMultisampled)
        return false;
    if (!logged)
    {
        logged = true;
        if (inputIsMultisampled)
            Logger::Log::Warning("RenderPipeline {} '{}': input '{}' is multisampled and the shader reads it with "
                                 "one sample (not a sampler2DMS), so {}. Resolve the input first: read the output "
                                 "of a DepthResolve node for a depth, or a one-sample resolve of a color.",
                                 nodeType, nodeId, inputName, skipped);
        else
            Logger::Log::Warning("RenderPipeline {} '{}': input '{}' has one sample and the shader reads it as a "
                                 "sampler2DMS, so {}. Feed a multisampled resource, or read the input through a "
                                 "sampler2D.",
                                 nodeType, nodeId, inputName, skipped);
    }
    return true;
}

// The inline capacity of a set-0 binding list. A pass names a few bindings, so a list stays on the stack; a longer
// list spills to the heap.
constexpr std::size_t kSet0InlineBindings = 32;

// The set0 binding indices one execute wrote.
using WrittenSet0Bindings = GameEngine::InlineVector<uint32_t, kSet0InlineBindings>;

// The black textures that an unwired sampled image of set 0 gets, one for each view dimension that the engine's
// shaders declare. A view of another dimension is an invalid bind group on WebGPU and an undefined read on Vulkan.
struct Set0BlackImages
{
    GameEngine::Rendering::TextureHandle View2D;
    GameEngine::Rendering::TextureHandle View2DArray;
    GameEngine::Rendering::TextureHandle Cube;
    GameEngine::Rendering::TextureHandle View3D;
};

// The black image of the view dimension that `binding` declares (imageDim: 2 = 2D, 3 = 3D, 4 = cube). Invalid for a
// dimension with no stand-in: 1D, a 3D array or a cube array.
inline GameEngine::Rendering::TextureHandle BlackImageFor(const Set0BlackImages& images,
                                                          const GameEngine::Rendering::DescriptorBinding& binding)
{
    switch (binding.imageDim)
    {
    case 2:
        return binding.imageArrayed ? images.View2DArray : images.View2D;
    case 3:
        return binding.imageArrayed ? GameEngine::Rendering::TextureHandle{} : images.View3D;
    case 4:
        return binding.imageArrayed ? GameEngine::Rendering::TextureHandle{} : images.Cube;
    default:
        return {};
    }
}

// Collects a placeholder write for each binding of `layout` that is not in `writtenBindings`. A sampled image gets the
// black image of its own view dimension. A binding with no valid placeholder goes to `missing`: a storage image, an
// acceleration structure, or a kind whose handle is invalid.
inline void CollectSet0PlaceholderWrites(
    const GameEngine::Rendering::DescriptorSetLayoutDesc& layout,
    std::span<const uint32_t> writtenBindings,
    GameEngine::Rendering::BufferHandle defaultBuffer,
    const Set0BlackImages& blackImages,
    GameEngine::Rendering::SamplerHandle defaultSampler,
    GameEngine::InlineVector<GameEngine::Rendering::DescriptorWrite, kSet0InlineBindings>& writes,
    GameEngine::InlineVector<uint32_t, kSet0InlineBindings>& missing)
{
    using GameEngine::Rendering::DescriptorType;
    using GameEngine::Rendering::DescriptorWrite;

    for (const auto& layoutBinding : layout.bindings)
    {
        if (std::find(writtenBindings.begin(), writtenBindings.end(), layoutBinding.binding) != writtenBindings.end())
            continue; // real bind already provided — never override it

        DescriptorWrite write{};
        write.Binding = layoutBinding.binding;
        write.Type = layoutBinding.type;
        bool hasPlaceholder = false;
        switch (layoutBinding.type)
        {
        case DescriptorType::StorageBuffer:
        case DescriptorType::UniformBuffer:
            write.Buffer = defaultBuffer;
            hasPlaceholder = defaultBuffer.IsValid();
            break;
        case DescriptorType::CombinedImageSampler:
            write.Texture = BlackImageFor(blackImages, layoutBinding);
            write.Sampler = defaultSampler;
            hasPlaceholder = write.Texture.IsValid() && defaultSampler.IsValid();
            break;
        case DescriptorType::Texture:
            write.Texture = BlackImageFor(blackImages, layoutBinding);
            hasPlaceholder = write.Texture.IsValid();
            break;
        case DescriptorType::Sampler:
            write.Sampler = defaultSampler;
            hasPlaceholder = defaultSampler.IsValid();
            break;
        case DescriptorType::StorageImage:
            // A storage-image write target must be real; defaulting it would
            // produce a useless dispatch. These are always explicitly provided,
            // so an unwired one is a genuine wiring error worth surfacing.
            break;
        case DescriptorType::AccelerationStructure:
            // There is no placeholder TLAS to fall back to, and a ray query
            // against an unwritten descriptor slot faults rather than shading
            // dark — report it as missing instead of pretending it is bound.
            break;
        }
        if (!hasPlaceholder)
        {
            missing.PushBack(layoutBinding.binding);
            continue;
        }
        writes.PushBack(write);
    }
}

// The set-0 writes of one pass, on the stack up to kSet0InlineBindings.
using Set0Writes = GameEngine::InlineVector<GameEngine::Rendering::DescriptorWrite, kSet0InlineBindings>;

// Adds a placeholder write for each binding of `layout` that `writes` leaves out, so no draw or dispatch reads an
// unbound descriptor. A storage image, an acceleration structure or a binding whose placeholder is invalid gets none.
// Warns once through `loggedOnce`, with the names of the bindings that got a placeholder or got none.
inline void CompleteSet0Writes(const GameEngine::Rendering::DescriptorSetLayoutDesc& layout,
                               const GameEngine::Rendering::ShaderMeta& meta,
                               Set0Writes& writes,
                               GameEngine::Rendering::BufferHandle defaultBuffer,
                               const Set0BlackImages& blackImages,
                               GameEngine::Rendering::SamplerHandle defaultSampler,
                               const std::string& nodeId,
                               bool& loggedOnce)
{
    using GameEngine::Rendering::DescriptorWrite;

    WrittenSet0Bindings writtenBindings;
    for (const DescriptorWrite& write : writes)
        writtenBindings.PushBack(write.Binding);
    const std::size_t passWrites = writes.Size();
    GameEngine::InlineVector<uint32_t, kSet0InlineBindings> missingBindings;
    CollectSet0PlaceholderWrites(layout, writtenBindings, defaultBuffer, blackImages, defaultSampler, writes,
                                 missingBindings);
    if (loggedOnce || (writes.Size() == passWrites && missingBindings.Empty()))
        return;

    loggedOnce = true;
    const auto bindingName = [&meta](uint32_t binding) { return Set0BindingName(meta, binding); };
    if (writes.Size() > passWrites)
    {
        const std::span<const DescriptorWrite> placeholders(writes.begin() + passWrites, writes.end());
        Logger::Log::Warning("RenderPipeline node '{}': auto-bound safe defaults for unwired set0 "
                             "bindings [{}] — wire these in the rendergraph to silence this.",
                             nodeId,
                             GameEngine::Join(placeholders | std::views::transform(&DescriptorWrite::Binding)
                                                  | std::views::transform(bindingName),
                                              ", "));
    }
    if (!missingBindings.Empty())
    {
        Logger::Log::Warning("RenderPipeline node '{}': set0 bindings [{}] are unwired and have no safe "
                             "default (storage-image write targets must be explicitly provided).",
                             nodeId, GameEngine::Join(missingBindings | std::views::transform(bindingName), ", "));
    }
}

// The set of one pass that holds `writes`. The device keeps the set while the layout and every write stay the same
// (IDevice::GetOrCreateDescriptorSet), so a still frame makes and writes no set. A buffer of the frame's upload ring
// moves every frame: with `perFrame`, the set is made from `desc` for this frame only and written in one batch.
inline GameEngine::Rendering::DescriptorSetHandle Set0ForPass(GameEngine::Rendering::IDevice& device,
                                                              const GameEngine::Rendering::DescriptorSetDesc& desc,
                                                              std::span<const GameEngine::Rendering::DescriptorWrite> writes,
                                                              bool perFrame)
{
    if (!perFrame)
        return device.GetOrCreateDescriptorSet(desc.layout, writes, desc.debugName);
    const GameEngine::Rendering::DescriptorSetHandle set = device.CreateDescriptorSet(desc);
    if (set.IsValid() && !writes.empty())
        device.WriteDescriptorSet(set, writes);
    return set;
}

// A set-0 binding of a shader: its index and its type in the set-0 layout.
struct Set0Slot
{
    uint32_t Binding = 0;
    GameEngine::Rendering::DescriptorType Type = GameEngine::Rendering::DescriptorType::UniformBuffer;
};

// The named set-0 bindings of a shader. A key views a binding name in the ShaderMeta, so the map must not outlive
// the meta. A node fills it when it loads its shader, so a pass finds a binding without a scan of the reflection.
using Set0Slots = GameEngine::FlatMap<std::string_view, Set0Slot>;

// Fills `slots` with each named set-0 binding of `meta`. A binding takes the type that `layout` gives it, or its
// reflected type when the layout does not hold it.
inline void ResolveSet0Slots(const GameEngine::Rendering::ShaderMeta& meta,
                             const GameEngine::Rendering::DescriptorSetLayoutDesc& layout,
                             Set0Slots& slots)
{
    slots.Clear();
    for (const auto& setMeta : meta.Sets)
    {
        if (setMeta.Set != 0)
            continue;
        for (const auto& bindingMeta : setMeta.Bindings)
        {
            if (bindingMeta.Name.empty())
                continue;
            Set0Slot slot{bindingMeta.Binding, static_cast<GameEngine::Rendering::DescriptorType>(bindingMeta.Type)};
            for (const auto& layoutBinding : layout.bindings)
            {
                if (layoutBinding.binding == bindingMeta.Binding)
                {
                    slot.Type = layoutBinding.type;
                    break;
                }
            }
            slots.InsertOrAssign(bindingMeta.Name, slot);
        }
        break;
    }
}
} // namespace GameEngine::Engine::Renderer::Pipeline::Nodes::Detail
