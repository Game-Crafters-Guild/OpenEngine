#include "FileSystem/NoFileIoScope.h"

namespace GameEngine::FileSystem
{
namespace
{
// The marks on the calling thread.
thread_local int t_NoFileIoDepth = 0;
} // namespace

NoFileIoScope::NoFileIoScope()
{
    ++t_NoFileIoDepth;
}

NoFileIoScope::~NoFileIoScope()
{
    --t_NoFileIoDepth;
}

bool NoFileIoScope::IsOn()
{
    return t_NoFileIoDepth > 0;
}

} // namespace GameEngine::FileSystem
