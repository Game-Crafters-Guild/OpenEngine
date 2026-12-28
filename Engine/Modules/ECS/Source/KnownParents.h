#pragma once

#include "ECS/ECS.h"
#include "Types/Types.h"

#include <cstddef>
#include <limits>
#include <mutex>
#include <span>

namespace GameEngine::ECS
{

class Archetype;
class World;

// The entities of one World that its parent relation names. It misses no parent. It can still hold one whose children
// are gone, until it reads all links again.
//
// A question reads only the links that can be new. A row that enters or moves stamps the change version of its chunk,
// and so does each write grant. The pointer of a grant can write after the question that read its chunk, until a row
// change ends it. So the gate is the last row change before the question: a grant after it is read again each time.
class KnownParents
{
  public:
    // `link` is the component with the parent's handle, `handleOffset` the byte offset of the handle inside it.
    KnownParents(ComponentTypeId link, uint32 handleOffset);

    // A call from two threads at once is safe while no thread writes a link or changes the structure.
    bool Contains(World& world, EntityHandle entity);

  private:
    void ReadNewLinks(World& world);
    void ReadLinksAfter(std::span<Archetype* const> archetypes, uint64 version);

    std::mutex m_Mutex;
    ComponentSignature m_LinkSignature;
    ComponentTypeId m_Link = 0;
    uint32 m_HandleOffset = 0;

    FastHashSet<EntityHandle, EntityHandleHash> m_Entities;
    // From this size on, the set reads all links again and drops the parents whose children are gone.
    std::size_t m_FullReadSize = 0;
    uint64 m_Gate = 0;
    // The newest stamp of a link column at the last look at the chunks.
    uint64 m_NewestStamp = 0;
    // The World's generation and the sum of the stamps of all archetypes with a link, at the last question. Within one
    // generation the sum only rises, so an equal sum says that no chunk with a link was stamped since: the copy of an
    // object without a parent leaves it as it was.
    std::size_t m_Generation = std::numeric_limits<std::size_t>::max();
    uint64 m_StampSum = 0;
};

} // namespace GameEngine::ECS
