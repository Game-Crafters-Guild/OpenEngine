#pragma once

#include "ECS/Entity.h"
#include "Inspectors/EditWindows/EditWindowScope.h"
#include "UndoRedo/History/HistoryWorldRef.h"

#include <functional>
#include <memory>
#include <vector>

namespace GameEngine
{
struct InspectorContext;
}

namespace GameEngine::Editor
{

/// The windows that the rows of an entity opened: color pickers, and lists that add a component. A window is for one
/// entity in one open scene: in another scene the same handle can name another entity. So a window writes nothing more
/// and closes when its entity is gone, its scene is another one, or Play begins or ends.
class EntityEditWindows
{
public:
    /// The scope for a window of `entity`, asked when the window opens; null when the entity is gone since this call.
    /// Valid while this object exists.
    std::function<EditWindowScope*()> ScopeFor(ECS::World* world, ECS::EntityHandle entity);

    /// Gives the rows of `context`, whose World and Entity are set, the scope for their windows, color pickers that
    /// open under it, and a GetWorld that ends with the scene of the entity.
    void Serve(InspectorContext& context);

    /// Closes the windows whose entity is gone, and each window when `isInPlay` is not the one of the last call. Call
    /// it once a frame.
    void Update(bool isInPlay);

private:
    struct Target
    {
        HistoryWorldRef World;
        ECS::EntityHandle Entity;

        bool IsThere() const;
    };
    struct Windows
    {
        Target Of;
        std::unique_ptr<EditWindowScope> Scope;
    };

    EditWindowScope* ScopeOf(const Target& target);

    std::vector<Windows> m_Windows; // one for each entity that had a window since Play last began or ended
    bool m_IsInPlay = false;
};

} // namespace GameEngine::Editor
