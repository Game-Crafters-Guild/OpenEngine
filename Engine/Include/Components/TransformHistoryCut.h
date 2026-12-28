#pragma once

namespace GameEngine::Components
{
/// Tag: the next extraction draws this entity with no motion: the previous model matrix of its instance is the current
/// one, and it has no previous skin palette. CutTransformHistory (HierarchyQueries.h) adds it; extraction removes it.
/// It has no fields, so the reflection scanner does not reflect it: no scene file and no script holds it.
struct TransformHistoryCut
{
};

} // namespace GameEngine::Components
