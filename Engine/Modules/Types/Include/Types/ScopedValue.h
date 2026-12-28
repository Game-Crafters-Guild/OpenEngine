#pragma once

#include "Types/Types.h"

#include <utility>

namespace GameEngine
{

/// Gives a variable a value for the time of a scope. Each exit gives it back the value from before, also an exception.
/// The move of a T must not throw.
template <typename T>
class ScopedValue
{
  public:
    ScopedValue(T& variable, T value) : m_Variable(variable), m_Before(std::exchange(variable, std::move(value))) {}
    ~ScopedValue() { m_Variable = std::move(m_Before); }
    DISALLOW_COPY_MOVE_AND_ASSIGN(ScopedValue);

  private:
    T& m_Variable;
    T m_Before;
};

} // namespace GameEngine
