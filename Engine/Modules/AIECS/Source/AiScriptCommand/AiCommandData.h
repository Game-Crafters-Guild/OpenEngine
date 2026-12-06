#pragma once

#include "ECS/ECS.h"
#include "Types/Types.h"

#include <span>
#include <vector>

namespace GameEngine::AIECS
{

// The data of the orders of one AI tick whose command takes a struct of its class (AiCommandDataKind::Struct). The AI
// systems of a schedule share one: the task batch of AiDecideSystem adds, AiApplySystem reads and empties it. The
// AiCommand of such an order holds the place of its entry in AiCommand::Argument.
class AiCommandData
{
public:
    // Adds the bytes of an order of `command` by `agent`, and returns the place for AiCommand::Argument.
    int32 Add(ECS::EntityHandle agent, uint16 command, std::span<const uint8> bytes)
    {
        m_Entries.push_back({agent, static_cast<uint32>(m_Bytes.size()), command, static_cast<uint16>(bytes.size())});
        m_Bytes.insert(m_Bytes.end(), bytes.begin(), bytes.end());
        return static_cast<int32>(m_Entries.size() - 1);
    }

    // The bytes at `place` when its entry matches the AI entity, the command and the size; empty else.
    std::span<const uint8> Find(int32 place, ECS::EntityHandle agent, uint16 command, uint32 size) const
    {
        if (place < 0 || static_cast<size_t>(place) >= m_Entries.size())
            return {};
        const Entry& entry = m_Entries[static_cast<size_t>(place)];
        if (entry.Agent != agent || entry.Command != command || entry.Size != size)
            return {};
        return std::span(m_Bytes).subspan(entry.Offset, entry.Size);
    }

    // Keeps the memory of the lists for the next AI tick.
    void Clear()
    {
        m_Entries.clear();
        m_Bytes.clear();
    }

private:
    struct Entry
    {
        ECS::EntityHandle Agent;
        uint32 Offset = 0;
        uint16 Command = 0;
        uint16 Size = 0;
    };

    std::vector<Entry> m_Entries;
    std::vector<uint8> m_Bytes;
};

} // namespace GameEngine::AIECS
