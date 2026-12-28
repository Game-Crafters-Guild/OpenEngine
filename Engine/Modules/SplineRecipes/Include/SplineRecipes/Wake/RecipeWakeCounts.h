#pragma once

#include "Types/Types.h"

namespace GameEngine::SplineRecipes
{

// What the recipe controllers did since they started, in recipes. An update in which nothing changed audits one
// recipe and observes none.
struct RecipeWakeCounts
{
    uint64 Observed = 0; // compared with their inputs because a signal named them, or because they wait
    uint64 Audited = 0;  // compared with no signal, one an update
    uint64 Missed = 0;   // audited recipes whose inputs had changed: a signal is missing
};

} // namespace GameEngine::SplineRecipes
