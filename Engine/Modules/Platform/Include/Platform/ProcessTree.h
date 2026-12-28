#pragma once

#if defined(_WIN32)
#include <chrono>
#include <vector>

namespace GameEngine::Platform
{
/// A program and all that it starts, held in a Windows job object. They end with this object and with the end of this
/// process, a crash included, unless Release() lets them go. It holds them also when this process is in a job itself.
class ProcessTree
{
public:
    ProcessTree() = default;
    ~ProcessTree();

    ProcessTree(const ProcessTree&) = delete;
    ProcessTree& operator=(const ProcessTree&) = delete;

    /// Holds the program with the handle `process`, once for each object. Create the program suspended and resume it
    /// after this call: what it starts before is not held. False, with the system's error in GetLastError, when the
    /// system refuses; the tree then holds nothing.
    bool Hold(void* process);

    /// Ends all held programs and returns at once. Each closes its files a moment later. A tree that holds nothing
    /// stays as it is.
    void Terminate();

    /// Waits, for at most `limit`, for the programs that Terminate() found. True when each has ended and has closed its
    /// files.
    bool WaitUntilEnded(std::chrono::milliseconds limit) const;

    /// Lets the held programs go on, whatever happens to this object. The tree then holds nothing.
    void Release();

private:
    void* m_Job = nullptr;           // HANDLE
    std::vector<void*> m_Terminated; // HANDLE of each program that Terminate() found
};
} // namespace GameEngine::Platform
#endif
