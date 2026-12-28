#include "Engine/Rendering/ConfirmTokenPool.h"

namespace GameEngine::Engine::Renderer
{

ConfirmTokenPool::Token ConfirmTokenPool::Acquire()
{
    // A token is free when only the pool holds it. The acquire fence orders the last holder's
    // release store and refcount drop before resetting the flag.
    for (const Token& token : m_Tokens)
    {
        if (token.use_count() == 1)
        {
            std::atomic_thread_fence(std::memory_order_acquire);
            token->store(false, std::memory_order_release);
            return token;
        }
    }
    Token fresh = std::make_shared<std::atomic<bool>>(false);
    m_Tokens.push_back(fresh);
    return fresh;
}

void ConfirmTokenPool::Clear()
{
    m_Tokens.clear();
}

}  // namespace GameEngine::Engine::Renderer
