#include "AssetOrders/MergedOrders.h"

#include "GitFolder.h"
#include "Types/PathUtils.h"

#include <fstream>

namespace GameEngine::AssetOrders
{
namespace fs = std::filesystem;

std::vector<std::vector<Fault>> PlayMergedOrders(std::span<const MergedOrder> orders, Identity identity,
                                                 const fs::path& folder)
{
    const fs::path ours = folder / "ours", theirs = folder / "theirs", merged = folder / "merged";
    std::vector<std::string> names;
    std::vector<OrderedProject> projects, colleagues;
    for (const MergedOrder& order : orders)
    {
        names.push_back("order" + std::to_string(names.size()));
        projects.emplace_back(ours / names.back(), identity, names.back()).Play(order.Before);
        projects.back().StartBranch();
        projects.back().Close();
    }

    const TestUtils::GitFolder ourGit(ours), theirGit(theirs), mergedGit(merged);
    ourGit.Init();
    std::ofstream(ours / ".gitattributes", std::ios::binary) << "AssetDatabase.assetdb merge=union\n";
    ourGit.CommitAll("before");
    ourGit.Run({"worktree", "add", "-q", "-b", "two", PathToUtf8(theirs)});
    for (size_t i = 0; i < orders.size(); ++i)
    {
        colleagues.emplace_back(theirs / names[i], projects[i]);
        if (*orders[i].Theirs != '\0')
        {
            colleagues[i].Open(); // a colleague opened the clone before the first step, also when that step has it closed
            colleagues[i].Play(orders[i].Theirs);
            colleagues[i].Close();
        }
        projects[i].Play(orders[i].Ours);
        projects[i].Close();
    }
    theirGit.CommitAll("theirs");
    ourGit.CommitAll("ours");
    ourGit.Run({"worktree", "add", "-q", "-b", "merged", PathToUtf8(merged)});
    // Without the setting, a new file in a folder that the other side renamed is a conflict.
    mergedGit.Run({"-c", "merge.directoryRenames=true", "merge", "-q", "--no-edit", "two"});

    std::vector<std::vector<Fault>> faults;
    for (size_t i = 0; i < orders.size(); ++i)
    {
        if (orders[i].HowItArrives == Arrival::TheirsBefore)
            projects[i].Take(theirs / names[i], Arrival::TableFirst);
        projects[i].Take(merged / names[i], orders[i].HowItArrives);
        projects[i].TakeWorkOf(colleagues[i]);
        projects[i].Play(orders[i].After);
        faults.push_back(projects[i].IsOpen() ? projects[i].FindFaults() : std::vector<Fault>());
        projects[i].Close();
        projects[i].Open();
        for (Fault& fault : projects[i].FindFaults())
            faults.back().push_back({fault.Kind, "after a start, " + std::move(fault.Text)});
        projects[i].Close();
    }
    return faults;
}

} // namespace GameEngine::AssetOrders
