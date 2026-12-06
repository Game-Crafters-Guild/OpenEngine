#pragma once

namespace GameEngine::FileSystem
{

/**
 * @brief Marks the calling thread, for the life of the scope, as a thread that must not reach the disk:
 * an asset load step, which runs on a compute worker and names its reads for the FileReadQueue.
 * Inside the mark, every FileSystem call that opens, stats, resolves, lists, copies, writes, renames,
 * locks or removes a file asserts (Debug). A direct std::filesystem call is not seen. Marks nest.
 */
class NoFileIoScope
{
  public:
    NoFileIoScope();
    ~NoFileIoScope();
    NoFileIoScope(const NoFileIoScope&) = delete;
    NoFileIoScope& operator=(const NoFileIoScope&) = delete;

    /// True while a mark is on for the calling thread.
    static bool IsOn();
};

} // namespace GameEngine::FileSystem
