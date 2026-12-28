#include "Engine/Build/NativeAotProject.h"

#include "Engine/Build/NativeAotPublish.h"
#include "NativeScripting/MsvcToolchain.h"
#include "Scripting/ScriptGeneratorFailures.h"
#include "Scripting/ScriptTargetFramework.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <sstream>
#include <utility>

namespace GameEngine
{

namespace
{

namespace fs = std::filesystem;

// obj/bin hold MSBuild outputs — including generated AssemblyInfo/
// attribute .cs files from any csproj that ever built under a root
// (the editor's own script compiles do). Sweeping them into the AOT
// compile duplicates assembly attributes (CS0579). Mirrors the
// generated hot-reload csproj's Exclude (ScriptManager.cpp).
std::string ObjBinExclude(const fs::path& root)
{
    return EscapeXml((root / "**" / "obj" / "**").generic_string(), XmlEscapeMode::Attribute) + ";" +
           EscapeXml((root / "**" / "bin" / "**").generic_string(), XmlEscapeMode::Attribute);
}

} // namespace

std::string GenerateNativeAotCsprojXml(const NativeAotProjectDesc& desc)
{
    std::string packageDefines;
    for (const std::string& define : desc.PackageDefines)
        packageDefines += ";" + define;

    // The language settings are the live compile's (CompileServerRequestDesc) and
    // the generated hot-reload csprojs', so code that compiles in the editor
    // compiles in the export.
    std::ostringstream f;
    f << R"(<Project Sdk="Microsoft.NET.Sdk">
  <PropertyGroup>
    <TargetFramework>)" << kScriptTargetFramework << R"(</TargetFramework>
    <PublishAot>true</PublishAot>
    <OptimizationPreference>Speed</OptimizationPreference>
    <AllowUnsafeBlocks>true</AllowUnsafeBlocks>
    <ImplicitUsings>enable</ImplicitUsings>
    <Nullable>enable</Nullable>
    )" << kGeneratorFailuresAreErrorsProperty;
    if (!packageDefines.empty())
    {
        f << R"(
    <DefineConstants>$(DefineConstants))" << EscapeXml(packageDefines, XmlEscapeMode::Attribute) << R"(</DefineConstants>)";
    }

    f << R"(
  </PropertyGroup>
  <ItemGroup>)";
    // No authored scripts, no glob: a glob that matches nothing can reach the compiler
    // as its literal text (CS2021, CS2001).
    if (!desc.ScriptSources.empty())
    {
        const fs::path scriptGlob = desc.ScriptSources / "**" / "*.cs";
        f << R"(
    <Compile Include=")" << EscapeXml(scriptGlob.generic_string(), XmlEscapeMode::Attribute)
          << R"(" Exclude=")" << ObjBinExclude(desc.ScriptSources) << R"(" />)";
    }

    // Package runtime C# modules compile INTO the single AOT assembly: their
    // sources join the project's (cross-package references resolve inside the
    // one compilation) and the union of package defines applies. A module
    // without sources ships its declared prebuilt assembly instead, linked by
    // reference and rooted below.
    std::vector<const PackageCodeModule*> prebuiltModules;
    for (const PackageCodeModule& module : desc.PackageModules)
    {
        if (module.Lang != PackageModuleRecord::ModuleLang::CSharp ||
            module.Kind != PackageModuleRecord::ModuleKind::Runtime)
            continue;
        if (module.RootDir.empty())
        {
            prebuiltModules.push_back(&module);
            f << R"(
    <Reference Include=")" << EscapeXml(module.AssemblyName, XmlEscapeMode::Attribute) << R"(">
      <HintPath>)" << EscapeXml((module.PrebuiltDir / (module.AssemblyName + ".dll")).generic_string(), XmlEscapeMode::Attribute)
              << R"(</HintPath>
    </Reference>)";
            continue;
        }
        const fs::path moduleGlob = module.RootDir / "**" / "*.cs";
        f << R"(
    <Compile Include=")" << EscapeXml(moduleGlob.generic_string(), XmlEscapeMode::Attribute)
          << R"(" Exclude=")" << ObjBinExclude(module.RootDir) << R"(" />)";
    }

    for (const fs::path& dll : desc.ReferenceDlls)
    {
        f << R"(
    <Reference Include=")" << EscapeXml(dll.stem().generic_string(), XmlEscapeMode::Attribute) << R"(">
      <HintPath>)" << EscapeXml(dll.generic_string(), XmlEscapeMode::Attribute) << R"(</HintPath>
    </Reference>)";
    }

    // The ge_scripts_* UnmanagedCallersOnly exports the Player resolves via
    // GetProcAddress live in GameEngine.Scripting.Runtime (a plain Reference).
    // ILC only emits native exports for the compiled assembly itself unless a
    // referenced assembly is named via --generateunmanagedentrypoints (this
    // item) — without it the published library exports nothing and the
    // packaged game's C# silently never ticks.
    //
    // The user scripts assembly must be rooted as well: its only entry points
    // are the source-generated [ModuleInitializer] registrations, which no
    // export references — unrooted, ILC trims the whole module, the module
    // initializer never runs at runtime startup, and GameSystemRunner
    // initializes with zero systems (CoreCLR avoids this by force-running
    // module constructors on assembly load; see HotReloadManager). This root
    // is also the invariant GameSystemRunner.DiscoverGameSystems' trim-warning
    // suppressions rely on (reflection over the rooted assembly cannot lose
    // types) — keep them in sync. A prebuilt package assembly is rooted for
    // the same reason: its module initializers are its only entry points.
    f << R"(
    <UnmanagedEntryPointsAssembly Include="GameEngine.Scripting.Runtime" />
    <TrimmerRootAssembly Include=")" << kNativeAotProjectName << R"(" />)";
    for (const PackageCodeModule* module : prebuiltModules)
    {
        f << R"(
    <TrimmerRootAssembly Include=")" << EscapeXml(module->AssemblyName, XmlEscapeMode::Attribute) << R"(" />)";
    }

    if (!desc.GeneratorDll.empty())
    {
        f << R"(
    <Analyzer Include=")" << EscapeXml(desc.GeneratorDll.generic_string(), XmlEscapeMode::Attribute) << R"(" />)";
    }

    f << R"(
  </ItemGroup>
</Project>
)";
    return f.str();
}

PublishEnvironment WaitForPublishEnvironment(const NativeScripting::MsvcToolchain& toolchain,
                                             const std::function<bool()>& isCanceled,
                                             const std::function<void()>& onWait)
{
    if (!toolchain.DetectionFinished())
        onWait();
    toolchain.WaitForDetection(isCanceled);
    PublishEnvironment environment;
    if (toolchain.DetectionFailed())
        environment.Error = "the C# scripts were not compiled: " + toolchain.DescribeWhatIsMissing();
    else if (!toolchain.EnvBatch().empty())
        environment.Edits = toolchain.CompilerEnvironment();
    return environment;
}

fs::path NativeAotIntermediateFolder()
{
    // The folder that a publish takes when no Platform property is set.
    return fs::path("obj") / "Release" / kScriptTargetFramework / PathFromUtf8(kNativeAotRuntimeIdentifier);
}

ProcessLaunch NativeAotPublishLaunch(const fs::path& dotnetExe, const fs::path& csproj, const fs::path& publishDir,
                                     std::optional<std::vector<Platform::EnvironmentEdit>> compilerEnvironment)
{
    // A global property: the environment and the project cannot change it, and MSBuild adds no folder to it.
    // MSBuild needs the separator at its end, which the empty last part gives.
    const std::string intermediateFolder =
        "/p:IntermediateOutputPath=" + (NativeAotIntermediateFolder() / "").generic_string();
    // The architecture of the runtime identifier. A Platform of the environment (x64 in a Visual Studio environment)
    // sets the target, and another architecture than the identifier's stops the publish (NETSDK1032).
    const std::string_view rid = kNativeAotRuntimeIdentifier;
    const std::string platform = "/p:Platform=" + std::string(rid.substr(rid.rfind('-') + 1));
    ProcessLaunch publish{.Executable = PathToUtf8(dotnetExe),
                          .Arguments = {"publish", PathToUtf8(csproj), "-r", std::string(kNativeAotRuntimeIdentifier),
                                        "-c", "Release", "/p:NativeLib=Shared", platform, intermediateFolder, "-o",
                                        PathToUtf8(publishDir)}};
    if (compilerEnvironment)
    {
        publish.Arguments.push_back("/p:IlcUseEnvironmentalTools=true");
        publish.Environment = std::move(*compilerEnvironment);
    }
    return publish;
}

} // namespace GameEngine
