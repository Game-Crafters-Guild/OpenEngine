#include "UI/BasicShape.h"

#include "Logger/Logger.h"

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

namespace GameEngine
{

namespace
{

// The interned shape styles: chunks that never move, so a reader needs no lock. Index 0 is the
// initial style. Few distinct styles exist (one for each authored combination), so a search serves.
constexpr size_t kShapeStyleChunkSize = 256;
constexpr size_t kShapeStyleChunkCount = 256;

struct ShapeStyleTable
{
    std::mutex Mutex;
    std::array<std::atomic<ShapeStyle*>, kShapeStyleChunkCount> Chunks{};
    std::vector<std::unique_ptr<ShapeStyle[]>> Owned;
    size_t Count = 1;
    bool LoggedFull = false;
};

ShapeStyleTable& ShapeStyles()
{
    static ShapeStyleTable s_Table;
    return s_Table;
}

const ShapeStyle kInitialShapeStyle{};

} // namespace

uint16_t InternShapeStyle(const ShapeStyle& style)
{
    if (style == kInitialShapeStyle)
        return 0;
    ShapeStyleTable& table = ShapeStyles();
    std::lock_guard lock(table.Mutex);
    for (size_t index = 1; index < table.Count; ++index)
    {
        if (GetShapeStyle(static_cast<uint16_t>(index)) == style)
            return static_cast<uint16_t>(index);
    }
    if (table.Count >= kShapeStyleChunkSize * kShapeStyleChunkCount)
    {
        if (!table.LoggedFull)
            Logger::Log::Warning("[UI] More than {} distinct shape-join, shape-part and shape-group combinations are "
                                 "in use; the rest paint without joining. Share fewer distinct shapes.",
                                 table.Count - 1);
        table.LoggedFull = true;
        return 0;
    }
    const size_t chunk = table.Count / kShapeStyleChunkSize;
    if (!table.Chunks[chunk].load(std::memory_order_relaxed))
    {
        table.Owned.push_back(std::make_unique<ShapeStyle[]>(kShapeStyleChunkSize));
        table.Chunks[chunk].store(table.Owned.back().get(), std::memory_order_release);
    }
    table.Chunks[chunk].load(std::memory_order_relaxed)[table.Count % kShapeStyleChunkSize] = style;
    // The release orders the entry's write before any reader that receives its index.
    std::atomic_thread_fence(std::memory_order_release);
    return static_cast<uint16_t>(table.Count++);
}

const ShapeStyle& GetShapeStyle(uint16_t index)
{
    if (index == 0)
        return kInitialShapeStyle;
    const ShapeStyle* chunk = ShapeStyles().Chunks[index / kShapeStyleChunkSize].load(std::memory_order_acquire);
    return chunk[index % kShapeStyleChunkSize];
}

} // namespace GameEngine
