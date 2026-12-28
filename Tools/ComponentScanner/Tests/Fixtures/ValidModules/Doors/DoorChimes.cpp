#include "Doors.h"

void Game::DoorChimes::RingAll(float dt)
{
    ForEach(First, dt);
}
