#pragma once

#include "AssetOrders/OrderedProject.h"

#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace GameEngine::AssetOrders
{

/// Steps of a person and a colleague on two branches, and the merge into the project of the person.
/// The steps of one person alone are all in Before.
struct MergedOrder
{
    const char* Before; ///< on the branch that both start from
    const char* Theirs;
    const char* Ours;
    Arrival HowItArrives;
    const char* After;
};

/// Plays all orders. Returns the faults of each order (OrderedProject::FindFaults): in the project as the last step left it,
/// when it is open then, and after one more start.
///
/// Each order is a folder of one repository in the empty `folder`, so one merge serves all. git merges the files with its
/// own search for renames, and the table keeps the lines of both sides.
std::vector<std::vector<Fault>> PlayMergedOrders(std::span<const MergedOrder> orders, Identity identity,
                                                 const std::filesystem::path& folder);

} // namespace GameEngine::AssetOrders
