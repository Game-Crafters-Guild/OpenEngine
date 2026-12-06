#include "AiScriptCommand/AiScriptCommandCalls.h"

#include "AIECS/AiCommand.h"
#include "AIECS/AiRegistry.h"
#include "AiScriptCommand/AiCommandData.h"
#include "Logger/Logger.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>
#include <span>

namespace GameEngine::AIECS
{

AiScriptCommandCalls::AiScriptCommandCalls(const AiRegistry& registry) : m_Registry(registry)
{
}

void AiScriptCommandCalls::Collect(ECS::EntityHandle agent, const AiCommand& order, const AiScriptCommand& script,
                                   const AiCommandData& data, bool hasStructData)
{
    std::array<uint8, sizeof(AiOrderData)> orderData{};
    std::span<const uint8> bytes;
    switch (script.DataKind)
    {
    case AiCommandDataKind::None:
        break;
    case AiCommandDataKind::OrderData:
    {
        const AiOrderData value{order.Target, order.Argument};
        std::memcpy(orderData.data(), &value, sizeof(value));
        bytes = orderData;
        break;
    }
    case AiCommandDataKind::Struct:
        // The number of a C++ order can name the place of another order's bytes, so only a marked order looks.
        if (hasStructData)
            bytes = data.Find(order.Argument, agent, order.Type, script.DataSize);
        if (bytes.empty())
        {
            ReportOrderWithoutData(order.Type, script);
            return;
        }
        break;
    }
    if (order.Type >= m_Orders.size())
        m_Orders.resize(size_t{order.Type} + 1);
    Orders& orders = m_Orders[order.Type];
    if (orders.Agents.empty())
        m_Pending.push_back(order.Type);
    orders.Agents.push_back(agent);
    orders.Data.insert(orders.Data.end(), bytes.begin(), bytes.end());
}

void AiScriptCommandCalls::Run(ECS::World& world)
{
    if (m_Pending.empty())
        return;
    // By the name, not by the id: a hot reload gives a new class another id than a new start does.
    std::sort(m_Pending.begin(), m_Pending.end(), [this](uint16 left, uint16 right)
              { return m_Registry.GetCommandName(left) < m_Registry.GetCommandName(right); });
    for (const uint16 command : m_Pending)
    {
        Orders& orders = m_Orders[command];
        // The walk took only loaded commands, and no code unloads during the calls.
        const AiScriptCommand* found = m_Registry.FindScriptCommand(command);
        assert(found != nullptr && "AiScriptCommandCalls: a command of the walk is not loaded");
        const AiScriptCommand& script = *found;
        AiScriptCommandCall call;
        call.World = reinterpret_cast<uint64>(&world);
        call.Agents = orders.Agents.data();
        call.Data = orders.Data.empty() ? nullptr : orders.Data.data();
        call.DataSize = script.DataSize;
        call.Count = static_cast<uint32>(orders.Agents.size());
        script.Function(script.Context, &call);
        orders.Agents.clear();
        orders.Data.clear();
    }
    m_Pending.clear();
}

void AiScriptCommandCalls::ReportOrderWithoutData(uint16 command, const AiScriptCommand& script)
{
    if (std::find(m_Reported.begin(), m_Reported.end(), command) != m_Reported.end())
        return;
    m_Reported.push_back(command);
    Logger::Log::Error("AiApplySystem: a C++ task gave the command '{}', and its C# class takes the data struct '{}', "
                       "which a C++ task cannot give, so the order is dropped. Give the command from a C# task, or let "
                       "its Apply take AiOrderData.",
                       m_Registry.GetCommandName(command), script.DataName);
}

} // namespace GameEngine::AIECS
