#pragma once

#include "AIECS/Assets/AiStateTree/AiStateTreeSource.h"
#include "AssetCore/GUID.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "Types/FunctionRef.h"
#include "Types/Types.h"

#include <span>
#include <string>
#include <vector>

namespace GameEngine::AIECS
{

/// Links the program files that the states of a program run (a state's "program") into one source, on the main thread
/// when a program compiles. The root of a run file is the one child of its run state, and each of its states gets the
/// id that a hash of the run state's id, the file's GUID and its id in the file gives.
class AiStateTreeLinker
{
public:
    /// One program file that a link can read.
    struct File
    {
        /// The current GUID of the file's asset; null for a file with no asset.
        GUID Id;
        /// The name of the file in a refusal, for example "Deer.scribe".
        std::string Name;
        const AiStateTreeSource* Source = nullptr;
    };

    /// A file that a state runs and the link's files do not hold.
    struct MissingFile
    {
        /// Its current GUID.
        GUID Id;
        /// The state that runs it in a refusal: "Deer.scribe: Mid.scribe: Hop (state 2)".
        std::string User;
    };

    /// The source of a linked program, with the file and the id in its file of each state.
    struct Linked
    {
        /// The states of all files with their ids in the linked program, and one list of each kind of name. The
        /// parameters are those of the outer file: an item of a run file reads the parameter that its run state gives.
        AiStateTreeSource Source;
        /// The GUID and the name of each file of the link: the outer file first.
        std::vector<GUID> Files;
        std::vector<std::string> FileNames;
        /// The index in Files of the file of each state, and its id in that file, by index of Source's states.
        std::vector<uint16> StateFiles;
        std::vector<uint32> StateFileIds;
    };

    /// `files` holds each file that the link can read; `resolve` gives the current GUID of the GUID that a state
    /// names (a former GUID of a renamed or merged asset). Both must outlive the linker.
    AiStateTreeLinker(std::span<const File> files, FunctionRef<GUID(const GUID&)> resolve);

    /// True when a state of `source` runs a program.
    static bool RunsPrograms(const AiStateTreeSource& source);
    /// Gives each file that `outer` runs, directly or through other files, once: in `outFound` when the link's files
    /// hold it, else in `outMissing`.
    void FindFiles(const File& outer, std::vector<const File*>& outFound, std::vector<MissingFile>& outMissing) const;
    /// The file of `id` in the link's files, or null.
    const File* FindFile(const GUID& id) const;
    /// Links `outer` and each file that it runs, which must be in the link's files, into `out`. False, with the
    /// refusal in `outError`: it starts with the outer file's name and states the fix.
    bool Link(const File& outer, Linked& out, std::string& outError) const;

private:
    // The current GUID of the program that state `index` of `source` runs; null when it runs none.
    GUID ProgramOf(const AiStateTreeSource& source, size_t index) const;
    // The refusal of the first chain of files that runs a file of the chain again; empty when there is none. A file
    // in `finished` has no such chain below it, so the walk reads each file once.
    std::string FindCycle(const File& file, std::vector<const File*>& chain, std::vector<size_t>& states,
                          FlatSet<GUID>& finished) const;
    // The levels of the deepest path of `file`, with the files that its states run. `levels` keeps the count of each
    // file that the walk read, so each file is read once.
    uint32 CountLevels(const File& file, FlatMap<GUID, uint32>& levels) const;

    std::span<const File> m_Files;
    FunctionRef<GUID(const GUID&)> m_Resolve;
};

} // namespace GameEngine::AIECS
