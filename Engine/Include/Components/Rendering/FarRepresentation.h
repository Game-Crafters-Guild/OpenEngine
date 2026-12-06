#pragma once

#include "Components/AssetRef.h"

namespace GameEngine::Components
{

// The far mark: the root of a placement that the model placement path made (ModelEntityFactory::CreateFromModel).
// The parts below it that draw Model are the placement. It asks for the model's impostor only while the model's
// Impostor switch (assets.lod.impostor) is on. Scenes and prefabs save it.
// @ge-no-add  written by the model placement path, not user-addable in the editor
// @ge-engine-internal the model placement path
struct FarRepresentation
{
    // The model whose parts below this entity form the placement.
    ModelRef Model;
};

} // namespace GameEngine::Components
