#pragma once

#include "AIECS/Assets/AiOptionSetData.h"
#include "AssetCore/DataAsset.h"

template <>
struct GameEngine::DataAssetFormat<GameEngine::AIECS::AiOptionSetData>
{
    static constexpr AssetType kType = AssetType::AiOptionSet;
    static constexpr const char* kNoun = "AI option set";
    static bool Parse(std::span<const uint8> bytes, AIECS::AiOptionSetData& data, std::string& error)
    {
        return AIECS::ParseAiOptionSet(DataAssetText(bytes), data, error);
    }
};

namespace GameEngine::AIECS
{

/// An option-set asset (<name>.aioptions). AiRegistry::CompileProgram turns its data into a program.
using AiOptionSetAsset = DataAsset<AiOptionSetData>;

} // namespace GameEngine::AIECS
