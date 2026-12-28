#include "Engine/Build/NativeScriptStaging.h"

#include "Logger/Logger.h"
#include "NativeScripting/BuildCacheRecord.h"
#include "NativeScripting/EngineBuildIdentity.h"
#include "NativeScripting/ModuleMark.h"
#include "Types/PathUtils.h"

#include <optional>
#include <string_view>
#include <system_error>

namespace fs = std::filesystem;

namespace GameEngine {

namespace {

// The editor loads each build from a copy under a content-addressed name
// ("UserScripts_1a2b3c4d.dll"). Strip that suffix so the packaged module ships
// under its plain name — which is also the PDB name its debug directory embeds.
std::string StripShadowCopySuffix(const std::string& stem)
{
    constexpr size_t kHashLen = 8;
    if (stem.size() <= kHashLen + 1 || stem[stem.size() - kHashLen - 1] != '_')
        return stem;
    const std::string_view hash(stem.data() + stem.size() - kHashLen, kHashLen);
    for (char c : hash)
    {
        const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!hex)
            return stem;
    }
    return stem.substr(0, stem.size() - kHashLen - 1);
}

} // namespace

NativeScriptStageOutcome StageNativeUserScriptsForPackage(const fs::path& projectRoot,
                                                          const fs::path& contentRoot,
                                                          const ShippedModuleNeeds& needs,
                                                          std::vector<std::string>& errors,
                                                          bool includeDebugSymbols)
{
    namespace ns = NativeScripting;

    // `projectRoot` is a project root or a package module's writable cache dir, as for
    // LoadPrebuiltUserModule. The record is in the cache of the running configuration.
    fs::path buildDir;
    const std::optional<ns::BuildCacheRecord> record =
        ns::FindNativeModuleBuildRecord(projectRoot, ns::EngineBuildConfiguration(), buildDir);
    if (!record)
    {
        Logger::Log::Info("Build: no native C++ user scripts to package (no build record)");
        return NativeScriptStageOutcome::NoScripts;
    }

    // From here on the project HAS a native module; anything that prevents packaging
    // it correctly is a build error — a "successful" build that runs without the
    // user's C++ gameplay is worse than a failed one.
    std::error_code ec;
    const std::optional<fs::path> recordedDll = PathFromUtf8IfValid(record->DllPath);
    if (!recordedDll)
    {
        errors.push_back("Native script module record has an invalid UTF-8 path; "
                         "rebuild the scripts in the editor, then package again");
        return NativeScriptStageOutcome::Failed;
    }
    fs::path srcDll = *recordedDll;
    if (srcDll.is_relative())
        srcDll = projectRoot / srcDll;
    if (!fs::exists(srcDll, ec))
    {
        errors.push_back("Native script module recorded but missing on disk: " + PathToUtf8(srcDll) +
                         " — rebuild the scripts in the editor, then package again");
        return NativeScriptStageOutcome::Failed;
    }

    // Ship-safety C2: the module must fit the engine that ships now. The Player compares both again at load time,
    // because somebody can swap a file after the export.
    if (!needs.Engine)
    {
        errors.push_back("The SDK does not say its engine version, so the native script module cannot be checked for "
                         "packaging. Build the Editor again, which stages the SDK");
        return NativeScriptStageOutcome::Failed;
    }
    const ns::ModuleMarkRead read = ns::ReadModuleMark(srcDll);
    if (const std::string mismatch = ns::DescribeModuleMarkMismatch(*needs.Engine, read); !mismatch.empty())
    {
        const std::string module = "The native script module '" + PathToUtf8(srcDll) + "' ";
        errors.push_back(read.IsReadable ? module + "does not fit the engine of this game: " + mismatch +
                                               ". Open the project in the editor, which builds the scripts again, then "
                                               "package again"
                                         : module + "cannot be read: " + mismatch + ", then package again");
        return NativeScriptStageOutcome::Failed;
    }
    if (read.Mark->PackageDefinitions != ns::HashPackageDefinitions(needs.PackageDefinitions))
    {
        errors.push_back("The native script module '" + PathToUtf8(srcDll) + "' was built while other packages were "
                         "enabled. Let the editor build the scripts again, then package again");
        return NativeScriptStageOutcome::Failed;
    }

    const std::string moduleName = StripShadowCopySuffix(PathToUtf8(srcDll.stem()));
    const std::string dllName = moduleName + PathToUtf8(srcDll.extension());
    const fs::path destDir = contentRoot / "NativeScripts";
    fs::create_directories(destDir, ec);
    fs::copy_file(srcDll, destDir / PathFromUtf8(dllName), fs::copy_options::overwrite_existing, ec);
    if (ec)
    {
        errors.push_back("Failed to stage native script module '" + dllName + "': " + ec.message());
        return NativeScriptStageOutcome::Failed;
    }

    // PDB: the one beside the shipped copy, which that build's link wrote; a later build's PDB would
    // not match the module. Missing symbols degrade crash reports, not the game, so the module ships
    // without them when there is none.
    bool stagedPdb = false;
    const fs::path srcPdb = srcDll.parent_path() / PathFromUtf8(moduleName + ".pdb");
    if (includeDebugSymbols && fs::is_regular_file(srcPdb, ec))
    {
        std::error_code pdbEc;
        fs::copy_file(srcPdb, destDir / PathFromUtf8(moduleName + ".pdb"), fs::copy_options::overwrite_existing, pdbEc);
        stagedPdb = !pdbEc;
    }
    if (includeDebugSymbols && !stagedPdb)
        Logger::Log::Info("Build: no PDB found for native script module '{}' — packaged without symbols", dllName);

    // Relocatable record: the DLL path is RELATIVE to the game root (= the Player's
    // project root), so the package survives being moved to another machine.
    if (!ns::WriteBuildCacheRecord(destDir, ns::BuildCacheRecord{record->Digest, "NativeScripts/" + dllName}))
    {
        errors.push_back("Failed to write the packaged native-script record; the game would load no user scripts");
        return NativeScriptStageOutcome::Failed;
    }

    Logger::Log::Info("Build: packaged native C++ user-script module '{}'{} into NativeScripts/", dllName,
                      stagedPdb ? " (+ PDB)" : "");
    return NativeScriptStageOutcome::Staged;
}

} // namespace GameEngine
