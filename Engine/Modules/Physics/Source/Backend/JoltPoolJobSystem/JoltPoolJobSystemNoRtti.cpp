#include "JoltPoolJobSystem.h"

namespace GameEngine::Physics
{
// This file builds without RTTI and holds the key function, so it holds the vtable. Include no
// header that throws or catches here.
int JoltPoolJobSystem::GetMaxConcurrency() const
{
    return m_MaxConcurrency;
}
} // namespace GameEngine::Physics
