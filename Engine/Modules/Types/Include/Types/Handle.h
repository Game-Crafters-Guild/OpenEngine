#pragma once

#include <cstdint>

namespace GameEngine
{

/// A reused slot's index and the slot's version when it issued the handle; a version of 0 names nothing.
/// Each kind is an alias with its own tag: two kinds never convert into each other or into an integer, and never
/// compare. The issuing pool owns the rule for what follows its last version.
template <typename Tag>
class Handle
{
  public:
    /// The handle that names nothing.
    constexpr Handle() = default;

    /// The handle of slot `index` at `version`. A version of 0 makes the handle none.
    constexpr explicit Handle(std::uint32_t index, std::uint32_t version) : m_Index(index), m_Version(version) {}

    /// The slot in the issuing pool.
    constexpr std::uint32_t Index() const { return m_Index; }

    /// The slot's version when it issued the handle; 0 for none.
    constexpr std::uint32_t Version() const { return m_Version; }

    /// False for none. True does not mean that the slot still holds this version: only the issuing pool knows.
    constexpr bool IsValid() const { return m_Version != 0; }

    friend constexpr bool operator==(Handle, Handle) = default;

  private:
    std::uint32_t m_Index = 0;
    std::uint32_t m_Version = 0;
};

} // namespace GameEngine
