#pragma once
#include <GameSDK/Component.h>

struct Inventory
{
    struct Slot : ECS::ComponentBase
    {
        int Count = 0;
    };
};
using InventorySlot = Inventory::Slot;
