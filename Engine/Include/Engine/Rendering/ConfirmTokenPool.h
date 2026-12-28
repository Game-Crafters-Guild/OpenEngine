#pragma once

#include <atomic>
#include <memory>
#include <vector>

namespace GameEngine::Engine::Renderer
{

// Recycles the execution confirmation tokens of recurring render-graph passes, so a warm pass makes no heap allocation.
// The pool grows only when every pooled token is still held by an unreset pass closure or by the owner.
// Not thread-safe: call Acquire() and Clear() only on the thread that declares the frame.
class ConfirmTokenPool
{
  public:
    using Token = std::shared_ptr<std::atomic<bool>>;

    ConfirmTokenPool() = default;
    ~ConfirmTokenPool() = default;
    ConfirmTokenPool(const ConfirmTokenPool&) = delete;
    ConfirmTokenPool& operator=(const ConfirmTokenPool&) = delete;

    // Returns a reset (false) token, reusing an idle pooled token or allocating a fresh one.
    Token Acquire();

    // Drops all pooled tokens (for example on device rebuild or session teardown).
    void Clear();

  private:
    std::vector<Token> m_Tokens;
};

}  // namespace GameEngine::Engine::Renderer
