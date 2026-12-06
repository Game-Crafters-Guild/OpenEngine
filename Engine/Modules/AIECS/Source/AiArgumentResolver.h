#pragma once

#include "AIECS/AiArgument.h"
#include "AIECS/AiRegistry.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <span>
#include <string>
#include <vector>

namespace GameEngine::AI
{
struct StateTreeCompileError;
}

namespace GameEngine::AIECS
{

struct AiStateTreeData;
struct AiStateTreeProgram;
struct AiStateTreeSource;

/// Checks the arguments of a registration and of a state-tree program file against the registry's argument lists,
/// and resolves a file's argument values into its program. Runs on the main thread while no AI system runs.
class AiArgumentResolver
{
public:
    explicit AiArgumentResolver(const AiRegistry& registry);

    /// Copies `arguments` into `out` with its stamp. False, with an error from `caller` that names `owner` ("the
    /// task 'Wait'"), when an argument has no name, the name of another argument or a default of another type.
    static bool CopyArguments(const char* caller, const std::string& owner, std::span<const AiArgument> arguments,
                              AiRegistry::ArgumentList& out);
    /// The refusal of the program file `file` that `user` ("Deer.scribe: Run away (state 2)") runs, when `assets`
    /// finds no asset with its GUID or an asset that is not a .scribe program; empty otherwise and with no lookup.
    static std::string CheckRunFile(const std::string& user, const GUID& file, const AiRegistry::AssetLookup& assets);
    /// The refusals of AiRegistry::CheckStateTreeArguments.
    std::vector<AI::StateTreeCompileError> Check(const AiStateTreeSource& source) const;
    /// Resolves the argument values of `data` into `out`, whose task ids are resolved, and compiles out.Program with
    /// one condition for each condition and set of values. The file must pass Check. False, with the refusal in
    /// `outError`, when it has more than kStateTreeNone such conditions or the definition does not compile.
    bool Resolve(const AiStateTreeData& data, AiStateTreeProgram& out, AI::StateTreeCompileError& outError) const;

private:
    // The scratch space of one Resolve: the values of a use, and the first condition of each hash of (id, values).
    struct ConditionScratch
    {
        std::vector<AiArgumentValue> Values;
        FastHashMap<uint64, uint32> ByKey;
    };

    // Sets `condition`, an index in the file's condition names, to the index in `out` of the condition of its id
    // (`conditionIds`) with the values of `given` and the defaults.
    void RemapCondition(uint16& condition, const std::vector<uint16>& conditionIds,
                        const FlatMap<std::string, AiArgumentValue>* given, ConditionScratch& scratch,
                        AiStateTreeProgram& out) const;

    const AiRegistry& m_Registry;
};

} // namespace GameEngine::AIECS
