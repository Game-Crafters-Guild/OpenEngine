#pragma once

// The writer of the layout history that StoredComponentBytes.h reads. Only the world migration records a change:
// a record of a change that did not happen maps correct stored bytes into wrong fields.

namespace GameEngine::ECS
{
struct ComponentLayoutChange;

class ComponentLayoutHistory
{
  public:
    /// Keeps the layout that `change` replaces and starts the next revision. Main thread, before the worlds migrate.
    /// Memory: one record (the field table of a component with its names and enumerators, and its default bytes) for
    /// each type and layout change of the process, and the newest layout of each type that changed. Only a reload that
    /// changes a layout adds to it. A record is never dropped: an undo step can be as old as the process.
    static void Record(const ComponentLayoutChange& change);
};
} // namespace GameEngine::ECS
