#pragma once

#if !defined(_WIN32)
#include <poll.h>
#include <string>
#include <unistd.h>

namespace GameEngine::TestUtils
{

// A shell command that exits 0 when the shell does not hold the descriptor that its argument "$0" names.
inline constexpr const char* kExitZeroWithoutDescriptor = "[ ! -e \"/dev/fd/$0\" ]";

// A pipe without close-on-exec. The pipe that a thread makes is one for a moment where the system cannot set the flag
// together with the pipe, so a program that another thread starts then can inherit it.
class InheritablePipe
{
public:
    InheritablePipe() : m_IsValid(::pipe(m_Ends) == 0) {}
    ~InheritablePipe()
    {
        ::close(m_Ends[0]);
        CloseWriteEnd();
    }
    InheritablePipe(const InheritablePipe&) = delete;
    InheritablePipe& operator=(const InheritablePipe&) = delete;

    bool IsValid() const { return m_IsValid; }
    std::string WriteEnd() const { return std::to_string(m_Ends[1]); }

    // Closes the write end of this process. True when the pipe then has its end of input: no other process holds it.
    bool EndsWithThisProcess()
    {
        CloseWriteEnd();
        pollfd readEnd{m_Ends[0], POLLIN, 0};
        return ::poll(&readEnd, 1, 0) == 1 && (readEnd.revents & POLLHUP) != 0;
    }

private:
    void CloseWriteEnd()
    {
        if (m_Ends[1] >= 0)
            ::close(m_Ends[1]);
        m_Ends[1] = -1;
    }

    int m_Ends[2] = {-1, -1};
    bool m_IsValid;
};

} // namespace GameEngine::TestUtils
#endif
