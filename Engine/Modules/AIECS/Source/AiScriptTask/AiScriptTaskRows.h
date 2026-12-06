#pragma once

#include "AIECS/AiArguments.h"
#include "AiScriptTask/AiScriptTaskRow.h"
#include "Types/Types.h"

#include <span>
#include <vector>

namespace GameEngine::AIECS
{

// The rows of one AI tick, the memory copies of their exits and the copies of their arguments structs. The AI systems
// of a schedule share one list for the rows of the main thread; each decide chunk keeps its own across AI ticks.
struct AiScriptTaskRows
{
    std::vector<AiScriptTaskRow> Rows;
    std::vector<uint32> Copies;
    std::vector<uint8> Arguments;

    // Adds an exit row, with a copy of the memory struct `memory`.
    void AddExit(AiScriptTaskRow row, std::span<const uint32> memory)
    {
        row.Kind = AiScriptTaskRowKind::Exit;
        row.Copy = static_cast<uint32>(Copies.size());
        Copies.insert(Copies.end(), memory.begin(), memory.end());
        Rows.push_back(row);
    }

    // Copies the arguments struct of the row's use, with the entities of its agent, and points the row at the copy.
    // The copy keeps the values of a program that a reload frees before the batch.
    void AddArguments(AiScriptTaskRow& row, const AiArguments& arguments, const ECS::World& world)
    {
        row.Arguments = static_cast<uint32>(Arguments.size());
        const size_t bytes = arguments.GetByteCount();
        Arguments.resize(Arguments.size() + bytes);
        arguments.WriteBytes(std::span(Arguments).last(bytes), world, row.Agent);
    }

    // Adds the rows and the copies of `other`, after the rows of this list.
    void Append(const AiScriptTaskRows& other)
    {
        const uint32 base = static_cast<uint32>(Copies.size());
        const uint32 argumentBase = static_cast<uint32>(Arguments.size());
        Copies.insert(Copies.end(), other.Copies.begin(), other.Copies.end());
        Arguments.insert(Arguments.end(), other.Arguments.begin(), other.Arguments.end());
        for (AiScriptTaskRow row : other.Rows)
        {
            row.Copy += base;
            row.Arguments += argumentBase;
            Rows.push_back(row);
        }
    }

    void Clear()
    {
        Rows.clear();
        Copies.clear();
        Arguments.clear();
    }
};

} // namespace GameEngine::AIECS
