#pragma once

#include <algorithm>
#include <cstdint>
#include <ranges>
#include <span>
#include <string>
#include <string_view>

#include "Logger/Logger.h"
#include "Rendering/Core/Device.h"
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

// Bind a storage image (a compute/fullscreen write target) to its reflected
// set0 binding, resolving the binding index from the shader's reflected name
// instead of a hard-coded literal.
//
// The AO / AutoExposure / DepthResolve node families each declare their
// storage-image write target with a fixed GLSL name (uDepthResolved, uAO,
// uAOOut). Resolving the index from reflection keeps the C++ bind in
// lockstep with a shader-side layout edit, where a hard-coded index would
// silently write the wrong binding.
//
// NamedDescriptorWriter has no storage-image path (DescriptorWriter models only
// buffers/textures/samplers), and the reflected binding TYPE cannot be trusted
// for images — ShaderMeta's kStorageImage(4)/kCombinedImageSampler(5) do not
// line up with DescriptorType's CombinedImageSampler(4)/StorageImage(5) — so the
// caller-known StorageImage type is written explicitly and only the index comes
// from reflection.
//
// Returns true when the name resolved in set0 and the write was issued.
inline bool BindStorageImageByName(GameEngine::Rendering::IDevice* device,
                                   GameEngine::Rendering::DescriptorSetHandle set0,
                                   const GameEngine::Rendering::ShaderMeta& meta,
                                   const std::string& name,
                                   GameEngine::Rendering::TextureHandle image)
{
    if (!device || !set0.IsValid() || !image.IsValid())
        return false;
    uint32_t binding = 0;
    GameEngine::Rendering::DescriptorType reflectedType{};
    if (!GameEngine::Rendering::TryGetSet0BindingByName(meta, name, binding, reflectedType))
        return false;
    GameEngine::Rendering::DescriptorSetUpdate u{};
    u.binding = binding;
    u.type = GameEngine::Rendering::DescriptorType::StorageImage;
    u.textures = {image};
    device->UpdateDescriptorSet(set0, u);
    return true;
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

// Collects a placeholder write for each binding of `layout` that is not in `writtenBindings`. A binding with no
// valid placeholder goes to `missing`: a storage image, an acceleration structure, or a kind whose handle is invalid.
inline void CollectSet0PlaceholderWrites(
    const GameEngine::Rendering::DescriptorSetLayoutDesc& layout,
    std::span<const uint32_t> writtenBindings,
    GameEngine::Rendering::BufferHandle defaultBuffer,
    GameEngine::Rendering::TextureHandle defaultTexture,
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
            write.Texture = defaultTexture;
            write.Sampler = defaultSampler;
            hasPlaceholder = defaultTexture.IsValid() && defaultSampler.IsValid();
            break;
        case DescriptorType::Texture:
            write.Texture = defaultTexture;
            hasPlaceholder = defaultTexture.IsValid();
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

// Writes a placeholder into each set-0 binding that the pass did not write, so no draw or dispatch reads an unbound
// descriptor. A storage image, an acceleration structure or a binding whose placeholder is invalid gets none; the
// node's one-time warning names it. Returns true when it wrote a placeholder.
inline bool DefaultFillUnwrittenSet0Bindings(
    GameEngine::Rendering::IDevice* device,
    GameEngine::Rendering::DescriptorSetHandle set0,
    const GameEngine::Rendering::DescriptorSetLayoutDesc& layout,
    const GameEngine::Rendering::ShaderMeta& meta,
    std::span<const uint32_t> writtenBindings,
    GameEngine::Rendering::BufferHandle defaultBuffer,
    GameEngine::Rendering::TextureHandle defaultTexture,
    GameEngine::Rendering::SamplerHandle defaultSampler,
    const std::string& nodeId,
    bool& loggedOnce)
{
    using GameEngine::Rendering::DescriptorWrite;

    if (!device || !set0.IsValid())
        return false;

    // The writes stay on the stack, and the device update writes its lists into the thread's scratch: a steady fill
    // allocates nothing on either path.
    GameEngine::InlineVector<DescriptorWrite, kSet0InlineBindings> writes;
    GameEngine::InlineVector<uint32_t, kSet0InlineBindings> missingBindings;
    CollectSet0PlaceholderWrites(layout, writtenBindings, defaultBuffer, defaultTexture, defaultSampler, writes,
                                 missingBindings);
    if (!writes.Empty())
        device->WriteDescriptorSet(set0, writes);

    if (!loggedOnce && (!writes.Empty() || !missingBindings.Empty()))
    {
        loggedOnce = true;
        const auto bindingName = [&meta](uint32_t binding) { return Set0BindingName(meta, binding); };
        if (!writes.Empty())
        {
            Logger::Log::Warning(
                "RenderPipeline node '{}': auto-bound safe defaults for unwired set0 "
                "bindings [{}] — wire these in the rendergraph to silence this.",
                nodeId,
                GameEngine::Join(writes | std::views::transform(&DescriptorWrite::Binding)
                                     | std::views::transform(bindingName),
                                 ", "));
        }
        if (!missingBindings.Empty())
        {
            Logger::Log::Warning(
                "RenderPipeline node '{}': set0 bindings [{}] are unwired and have no safe "
                "default (storage-image write targets must be explicitly provided).",
                nodeId, GameEngine::Join(missingBindings | std::views::transform(bindingName), ", "));
        }
    }

    return !writes.Empty();
}
} // namespace GameEngine::Engine::Renderer::Pipeline::Nodes::Detail
