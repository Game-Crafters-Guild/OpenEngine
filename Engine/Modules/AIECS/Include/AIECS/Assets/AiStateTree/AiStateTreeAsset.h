#pragma once

#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "AssetCore/DataAsset.h"

template <>
struct GameEngine::DataAssetFormat<GameEngine::AIECS::AiStateTreeData>
{
    static constexpr AssetType kType = AssetType::AiStateTree;
    static constexpr const char* kNoun = "AI program";
    static bool Parse(std::span<const uint8> bytes, AIECS::AiStateTreeData& data, std::string& error)
    {
        return AIECS::ParseAiStateTree(DataAssetText(bytes), data, error);
    }
};

namespace GameEngine::AIECS
{

/// A state-tree program asset (<name>.scribe). Its data holds the compiled program and its task,
/// condition and input names.
using AiStateTreeAsset = DataAsset<AiStateTreeData>;

} // namespace GameEngine::AIECS
