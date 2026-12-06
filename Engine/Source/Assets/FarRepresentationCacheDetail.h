#pragma once

// The far form cache's internal steps, beside FarRepresentationCache.cpp so that its tests reach them.

#include "Assets/FarRepresentationCache.h"

#include <functional>
#include <span>

namespace GameEngine
{

/// Every asset reachable from `roots` through `dependencies`, each once, roots excluded, sorted by GUID.
/// A cycle ends where it closes. `dependencies` gives one asset's direct edges.
Vector<GUID> CollectFarDependencyClosure(std::span<const GUID> roots,
                                         const std::function<Vector<GUID>(const GUID&)>& dependencies);

/// The assets the Source row reads for `model` drawn with `combination`: each registered material, then the
/// closure of the edges of those materials and of the model. The model and a null material are not inputs.
Vector<GUID> CollectFarSourceAssets(const GUID& model, const FarCombination& combination,
                                    const std::function<bool(const GUID&)>& isRegistered,
                                    const std::function<Vector<GUID>(const GUID&)>& dependencies);

/// True for a layout the bake can write: from 2 to kFarFormFrameCount frames per side, a frame side that is a
/// power of two from kFarFormSmallestFrameSize to kFarFormLargestFrameSize, its mip count, and a finite
/// sphere with a positive radius.
bool IsValidFarFormLayout(const FarFormLayout& layout);

} // namespace GameEngine
