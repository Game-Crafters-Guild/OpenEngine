#pragma once

#include <Metal/Metal.hpp>

#include <cstddef>
#include <cstdint>
#include <vector>

namespace GameEngine
{
namespace Rendering
{

class MetalIndirectCountResources;

// The memory one command buffer's indirect-count draws use: indirect command
// buffer pages that the translate kernel encodes draws into, and shared upload
// pages for the translate tables and the execution ranges. Taken from the
// device's pool when a command buffer first needs it and returned once that
// command buffer completes, so pages are never rewritten while the GPU reads
// them for an earlier command buffer.
//
// Command pages are reused pass by pass inside one command buffer
// (ReuseCommands); the command list orders that reuse with fences. Upload
// pages are append-only for the command buffer's life: the CPU writes them
// while recording, so a later pass must never overwrite what an earlier
// pass's translate dispatch will read.
class MetalIndirectCommandArena
{
  public:
    struct CommandRange
    {
        MTL::IndirectCommandBuffer* CommandBuffer = nullptr; // nullptr when every reserved page is full
        uint32_t FirstCommand = 0;
        uint32_t CommandCount = 0;
    };

    struct UploadRange
    {
        MTL::Buffer* Buffer = nullptr; // nullptr when allocation failed
        size_t Offset = 0;
        uint8_t* Data = nullptr;
        uint64_t GpuAddress = 0;
    };

    MetalIndirectCommandArena(MetalIndirectCountResources& resources, NS::SharedPtr<MTL::ResidencySet> residency);
    ~MetalIndirectCommandArena();

    MetalIndirectCommandArena(const MetalIndirectCommandArena&) = delete;
    MetalIndirectCommandArena& operator=(const MetalIndirectCommandArena&) = delete;

    // Makes command pages until they hold `commands` commands, or until Metal refuses one. Call it while no
    // encoder that writes to or executes this arena's commands has been created since ReuseCommands or Reset.
    void ReserveCommands(uint32_t commands);
    // Between one and `count` consecutive commands in one reserved page, or no command buffer when every
    // reserved page is full.
    CommandRange AllocateCommands(uint32_t count);
    // Makes every command page free again for the next pass and clears the
    // upload page refusal.
    void ReuseCommands();
    // `bytes` of 16-byte-aligned shared memory; grows the arena when needed. After Metal refuses a page, no
    // new one is tried until ReuseCommands or Reset.
    UploadRange AllocateUpload(size_t bytes);
    // Attach after the last allocation. No other command buffer can change this set until Reset.
    void BindResidency(MTL::CommandBuffer* buffer);
    // Makes every page free again for reuse. Call it only after the GPU finishes with the arena.
    void Reset();

  private:
    struct CommandPage
    {
        MTL::IndirectCommandBuffer* Buffer = nullptr; // owned (+1)
        uint32_t Used = 0;
    };

    struct UploadPage
    {
        MTL::Buffer* Buffer = nullptr; // owned (+1)
        size_t Used = 0;
    };

    MetalIndirectCountResources& m_Resources;
    NS::SharedPtr<MTL::ResidencySet> m_ResidencySet;
    bool m_PagesAdded = false;
    std::vector<CommandPage> m_CommandPages;
    size_t m_CurrentCommandPage = 0;
    std::vector<UploadPage> m_UploadPages;
    size_t m_CurrentUploadPage = 0;
    // Metal refused an upload page in this pass: no new one is tried.
    bool m_UploadPageRefused = false;
};

} // namespace Rendering
} // namespace GameEngine
