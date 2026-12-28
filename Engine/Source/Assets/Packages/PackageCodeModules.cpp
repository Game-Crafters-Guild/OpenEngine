#include "Assets/Packages/PackageCodeModules.h"

#include "Assets/Packages/PackageCodeDiscovery.h"
#include "Assets/Packages/PackageGitSource.h"
#include "AssetCore/EditorOnlyAssetPath.h"
#include "NativeScripting/BuildCacheRecord.h" // ToHexDigest
#include "NativeScripting/EngineBuildIdentity.h"
#include "NativeScripting/NativeBuildConfig.h"
#include "Logger/Logger.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <iterator>

namespace GameEngine
{

namespace
{

void AppendIfAbsent(std::vector<std::string>& out, std::string value)
{
    if (std::find(out.begin(), out.end(), value) == out.end())
        out.push_back(std::move(value));
}

void AppendUnique(std::vector<std::string>& out, const std::vector<std::string>& values)
{
    for (const std::string& v : values)
        AppendIfAbsent(out, v);
}

// Per-package derived data, computed in one topo pass over MountOrder (which is
// already dependencies-first, so a package's dependencies are always present in
// these maps by the time it is visited).
struct PackageDerived
{
    std::vector<std::string> EffectiveDefines;    // deps' first, then own
    FlatSet<std::string> DependencyClosure;       // transitive dependency package names
    std::string RuntimeCSharpAssembly;            // empty when the package has none
    std::string EditorCSharpAssembly;             // empty when the package has none
};

// The code modules under every enabled package's root, keyed by package name.
// Walked once per collection: both passes below need the same answer.
FlatMap<std::string, std::vector<DiscoveredPackageModule>> DiscoverAll(const PackageResolution& resolution)
{
    FlatMap<std::string, std::vector<DiscoveredPackageModule>> discovered;
    for (const ResolvedPackage& pkg : resolution.MountOrder)
        discovered.InsertOrAssign(pkg.Manifest.Name, ModulesDeliveredBy(pkg));
    return discovered;
}

// The `prebuilt` directory a package declares for one of its modules, absolute,
// or empty when it declares none. This is the one module fact the scan cannot
// answer: a shipped .dll is not an asset type, so a binaries directory is
// invisible to discovery. The declaration is matched to a delivered module by
// (language, kind); a record the scan found no sources for is itself a
// binaries-only module (ModulesDeliveredBy), so every declaration lands.
std::filesystem::path DeclaredPrebuiltDir(const ResolvedPackage& pkg,
                                          PackageModuleRecord::ModuleLang lang,
                                          PackageModuleRecord::ModuleKind kind)
{
    for (const PackageModuleRecord& record : pkg.Manifest.Modules)
    {
        if (record.Lang != lang || record.Kind != kind || record.Prebuilt.empty())
            continue;
        // Manifest dirs conventionally end with '/' ("Binaries/"); normalize the
        // trailing separator away so downstream path comparisons are exact.
        return NormalizeDirectory(pkg.RootDir / record.Prebuilt);
    }
    return {};
}

FlatMap<std::string, PackageDerived> ComputeDerived(
    const PackageResolution& resolution,
    const FlatMap<std::string, std::vector<DiscoveredPackageModule>>& discovered)
{
    FlatMap<std::string, PackageDerived> derived;
    for (const ResolvedPackage& pkg : resolution.MountOrder)
    {
        PackageDerived d;
        for (const auto& [depName, range] : pkg.Manifest.Dependencies)
        {
            const PackageDerived* dependency = derived.Find(depName);
            if (!dependency)
                continue; // dep not in the enabled set (resolver already reported)
            AppendUnique(d.EffectiveDefines, dependency->EffectiveDefines);
            d.DependencyClosure.Insert(depName);
            for (const std::string& name : dependency->DependencyClosure)
                d.DependencyClosure.Insert(name);
        }
        AppendIfAbsent(d.EffectiveDefines, PackageDefine(pkg.Manifest.Name));

        const std::string baseName = PackageAssemblyName(pkg.Manifest.Name);
        for (const DiscoveredPackageModule& module : *discovered.Find(pkg.Manifest.Name))
        {
            if (module.Lang != PackageModuleRecord::ModuleLang::CSharp)
                continue;
            if (module.Kind == PackageModuleRecord::ModuleKind::Runtime)
                d.RuntimeCSharpAssembly = baseName;
            else
                d.EditorCSharpAssembly = baseName + ".Editor";
        }
        derived.InsertOrAssign(pkg.Manifest.Name, std::move(d));
    }
    return derived;
}

// `dir` spelled from `moduleRoot` when it is the root or inside it, compared by the letter case rule of the
// platform's default volume (FoldPathCaseForCompare); empty when it is outside. The root's spelling is kept for later compares.
std::filesystem::path UnderModuleRoot(const std::filesystem::path& dir, const std::filesystem::path& moduleRoot)
{
    const std::filesystem::path foldedDir = FoldPathCaseForCompare(dir);
    const std::filesystem::path foldedRoot = FoldPathCaseForCompare(moduleRoot);
    if (foldedDir == foldedRoot)
        return moduleRoot;
    const std::filesystem::path relative = RelativePathUnderRoot(foldedDir, foldedRoot);
    if (relative.empty())
        return {};
    std::vector<std::filesystem::path> segments(dir.begin(), dir.end());
    std::filesystem::path spelled = moduleRoot;
    const auto segmentCount = static_cast<std::ptrdiff_t>(std::distance(relative.begin(), relative.end()));
    for (auto it = segments.end() - segmentCount; it != segments.end(); ++it)
        spelled /= *it;
    return spelled;
}

// The public include folders of one C++ module of `pkg` (PackageCodeModule::PublicIncludeDirs).
std::vector<std::filesystem::path> PublicIncludeDirsOf(const ResolvedPackage& pkg, const DiscoveredPackageModule& module)
{
    std::vector<std::filesystem::path> dirs;
    if (module.RootDir.empty())
        return dirs; // binaries only: no headers to give
    if (!pkg.Manifest.PublicInclude)
    {
        const std::filesystem::path dir = module.RootDir / "Include";
        std::error_code ec;
        if (std::filesystem::is_directory(dir, ec))
            dirs.push_back(dir);
        return dirs;
    }
    const bool editorHalf = module.Kind == PackageModuleRecord::ModuleKind::Editor;
    for (const std::string& folder : *pkg.Manifest.PublicInclude)
    {
        if (IsEditorOnlyAssetPath(folder) != editorHalf)
            continue;
        // The digest and the watcher of a dependent cover the module root, and outside it only the files that
        // a Ninja build of the dependent listed (NativeSourceTree).
        std::filesystem::path dir = UnderModuleRoot(NormalizeDirectory(pkg.RootDir / folder), module.RootDir);
        if (dir.empty())
        {
            const std::string moduleRoot = PathToUtf8(module.RootDir.lexically_relative(pkg.RootDir));
            Logger::Log::Error("[Packages] package '{}': the public include folder '{}' is not inside the folder of "
                               "its C++ module, '{}'. An edit of its headers rebuilds the modules that include them "
                               "only when their builds run with Ninja. Move the folder into '{}', or remove it from "
                               "\"publicInclude\" in package.json. The folder is not used.",
                               pkg.Manifest.Name, folder, moduleRoot, moduleRoot);
            continue;
        }
        dirs.push_back(std::move(dir));
    }
    return dirs;
}

// A dependency on `module` that reaches its public include folders.
NativeScripting::NativeModuleDependency NativeDependencyOn(const PackageCodeModule& module)
{
    return NativeScripting::NativeModuleDependency{module.AssemblyName, module.PackageName, module.RootDir,
                                                   module.PackageRootDir, module.PublicIncludeDirs};
}

// PackageCodeModule::NativeDependencyModules of `dependent`, a C++ module of `modules`. `modules`
// is in mount order, so the dependencies come first and the dependent's own runtime half last.
std::vector<std::string> NativeDependencyModulesOf(const PackageCodeModule& dependent,
                                                   const std::vector<PackageCodeModule>& modules,
                                                   const FlatSet<std::string>& dependencyClosure)
{
    const bool editorDependent = dependent.Kind == PackageModuleRecord::ModuleKind::Editor;
    std::vector<std::string> dependencies;
    for (const PackageCodeModule& module : modules)
    {
        if (module.Lang != PackageModuleRecord::ModuleLang::Cpp || module.RootDir.empty())
            continue;
        const bool runtimeModule = module.Kind == PackageModuleRecord::ModuleKind::Runtime;
        const bool ownRuntimeHalf = module.PackageName == dependent.PackageName && editorDependent && runtimeModule;
        const bool ofTheClosure =
            dependencyClosure.Contains(module.PackageName) && (runtimeModule || editorDependent);
        if (ownRuntimeHalf || ofTheClosure)
            dependencies.push_back(module.AssemblyName);
    }
    return dependencies;
}

} // namespace

std::vector<DiscoveredPackageModule> ModulesDeliveredBy(const ResolvedPackage& package)
{
    std::vector<DiscoveredPackageModule> modules =
        DiscoverPackageCodeModules(package.RootDir, package.Manifest.Name);
    for (const PackageModuleRecord& record : package.Manifest.Modules)
    {
        if (record.Prebuilt.empty())
            continue;
        const bool hasSources =
            std::any_of(modules.begin(), modules.end(), [&record](const DiscoveredPackageModule& module) {
                return module.Lang == record.Lang && module.Kind == record.Kind;
            });
        if (hasSources)
            continue;
        DiscoveredPackageModule binariesOnly;
        binariesOnly.Kind = record.Kind;
        binariesOnly.Lang = record.Lang;
        modules.push_back(binariesOnly);
    }
    std::stable_sort(modules.begin(), modules.end(),
                     [](const DiscoveredPackageModule& a, const DiscoveredPackageModule& b) {
                         const auto rank = [](const DiscoveredPackageModule& m) {
                             return (m.Lang == PackageModuleRecord::ModuleLang::Cpp ? 2 : 0) +
                                    (m.Kind == PackageModuleRecord::ModuleKind::Editor ? 1 : 0);
                         };
                         return rank(a) < rank(b);
                     });
    return modules;
}

std::string PackageAssemblyName(std::string_view packageName)
{
    std::string out;
    out.reserve(packageName.size());
    bool startOfWord = true;
    for (char c : packageName)
    {
        if (c == '@')
            continue;
        if (c == '/' || c == '.' || c == '-')
        {
            startOfWord = true;
            continue;
        }
        if (startOfWord && c >= 'a' && c <= 'z')
            c = static_cast<char>(c - 'a' + 'A');
        out.push_back(c);
        startOfWord = false;
    }
    return out;
}

std::vector<PackageCodeModule> CollectPackageCodeModules(const PackageResolution& resolution,
                                                         bool editorContext)
{
    const FlatMap<std::string, std::vector<DiscoveredPackageModule>> discovered = DiscoverAll(resolution);
    const FlatMap<std::string, PackageDerived> derived = ComputeDerived(resolution, discovered);

    std::vector<PackageCodeModule> modules;
    for (const ResolvedPackage& pkg : resolution.MountOrder)
    {
        const PackageDerived& d = *derived.Find(pkg.Manifest.Name);

        for (const DiscoveredPackageModule& found : *discovered.Find(pkg.Manifest.Name))
        {
            const bool isEditorKind = found.Kind == PackageModuleRecord::ModuleKind::Editor;
            if (isEditorKind && !editorContext)
                continue; // Editor-kind modules never exist outside the editor.

            PackageCodeModule module;
            module.PackageName = pkg.Manifest.Name;
            module.AssemblyName = PackageAssemblyName(pkg.Manifest.Name);
            if (isEditorKind)
                module.AssemblyName += ".Editor";
            module.Kind = found.Kind;
            module.Lang = found.Lang;
            module.RootDir = found.RootDir;
            module.PackageRootDir = pkg.RootDir;
            module.SourceKind = pkg.SourceKind;
            // Git entries and installed Engine packages are immutable. Their
            // generated projects and binaries use the managed native cache,
            // isolated by package/cache identity and the running engine's interface.
            // Its Windows root stays short independently of LOCALAPPDATA depth.
            module.CacheDir =
                pkg.SourceKind == PackageSourceKind::Git ||
                        pkg.SourceKind == PackageSourceKind::Engine
                    ? PackageCacheDerivedNativeRoot(GlobalPackageCacheRoot(),
                                                    pkg.RootDir.filename().string(),
                                                    NativeScripting::ToHexDigest(NativeScripting::EngineInterface()))
                    : pkg.RootDir / ".Cache";
#if !defined(__EMSCRIPTEN__)
            module.UsesManagedNativeCache =
                pkg.SourceKind == PackageSourceKind::Git || pkg.SourceKind == PackageSourceKind::Engine;
#endif
            module.PrebuiltDir = DeclaredPrebuiltDir(pkg, found.Lang, found.Kind);
            if (found.Lang == PackageModuleRecord::ModuleLang::Cpp)
                module.PublicIncludeDirs = PublicIncludeDirsOf(pkg, found);
            module.Defines = d.EffectiveDefines;
            for (const auto& [depName, range] : pkg.Manifest.Dependencies)
                module.DependencyPackages.push_back(depName);

            for (const std::string& depName : d.DependencyClosure)
            {
                const PackageDerived* dependency = derived.Find(depName);
                if (!dependency)
                    continue;
                if (!dependency->RuntimeCSharpAssembly.empty())
                    module.DependencyAssemblies.push_back(dependency->RuntimeCSharpAssembly);
                if (isEditorKind && !dependency->EditorCSharpAssembly.empty())
                    module.DependencyAssemblies.push_back(dependency->EditorCSharpAssembly);
            }

            modules.push_back(std::move(module));
        }
    }

    for (PackageCodeModule& module : modules)
    {
        if (module.Lang == PackageModuleRecord::ModuleLang::Cpp)
            module.NativeDependencyModules =
                NativeDependencyModulesOf(module, modules, derived.Find(module.PackageName)->DependencyClosure);
    }
    return modules;
}

std::vector<std::string> CollectAllPackageDefines(const PackageResolution& resolution)
{
    std::vector<std::string> defines;
    for (const ResolvedPackage& pkg : resolution.MountOrder)
        AppendIfAbsent(defines, PackageDefine(pkg.Manifest.Name));
    return defines;
}

std::vector<NativeScripting::NativeModuleDependency> NativeDependenciesOf(
    const PackageCodeModule& dependent, const std::vector<PackageCodeModule>& modules)
{
    std::vector<NativeScripting::NativeModuleDependency> dependencies;
    for (const std::string& name : dependent.NativeDependencyModules)
    {
        const auto it = std::find_if(modules.begin(), modules.end(), [&name](const PackageCodeModule& module) {
            return module.Lang == PackageModuleRecord::ModuleLang::Cpp && module.AssemblyName == name;
        });
        if (it == modules.end())
            continue;
        NativeScripting::NativeModuleDependency dependency = NativeDependencyOn(*it);
        if (it->PackageName == dependent.PackageName)
            dependency.IncludeDirs.push_back(it->RootDir);
        if (!dependency.IncludeDirs.empty())
            dependencies.push_back(std::move(dependency));
    }
    return dependencies;
}

std::vector<NativeScripting::NativeModuleDependency> CollectProjectNativeDependencies(
    const std::vector<PackageCodeModule>& modules)
{
    std::vector<NativeScripting::NativeModuleDependency> dependencies;
    for (const PackageCodeModule& module : modules)
    {
        if (module.Lang == PackageModuleRecord::ModuleLang::Cpp &&
            module.Kind == PackageModuleRecord::ModuleKind::Runtime && !module.PublicIncludeDirs.empty())
            dependencies.push_back(NativeDependencyOn(module));
    }
    return dependencies;
}

} // namespace GameEngine
