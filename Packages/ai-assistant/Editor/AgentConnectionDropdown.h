#pragma once

#include <string>
#include <string_view>

namespace GameEngine
{
class Dropdown;

/// The AI Assistant panel's connection dropdown: it offers every connection, shows the stored
/// one and stores the one the user picks (AiAssistantSettings::SetProvider). The last row, Set
/// up..., is an action that opens Settings > AI Assistant and selects nothing. The open list is as
/// wide as its longest name, within the panel. A narrow panel cuts the name in the closed dropdown in
/// its middle, so "Claude (Subscription)" and "Claude (API key)" keep the ends that differ. The
/// tooltip's first line is the whole name of the selected connection.
class AgentConnectionDropdown
{
public:
    /// The value of the Set up... row; no connection has it.
    static constexpr std::string_view kSetUpValue = "set-up";

    /// Fills `dropdown` with the connections; the dropdown must outlive this object.
    explicit AgentConnectionDropdown(Dropdown& dropdown);

    /// Selects the connection `providerId` and names it in the tooltip.
    void Show(const std::string& providerId);

private:
    Dropdown& m_Dropdown;
};

} // namespace GameEngine
