#include "Scripting/PackageScriptCompile.h"
#include "Scripting/PathResolver.h"
#include "Scripting/ScriptGeneratorFailures.h"
#include "Scripting/ScriptTargetFramework.h"
#include "ScriptBuildInputs.h"

#include "Jobs/CompileServerClient.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <format>
#include <sstream>
#include <system_error>

namespace GameEngine
{

namespace
{

// Paths go out as generic UTF-8 text, which the server reads. They are not escaped:
// a Windows file name holds no quote, and the generic form holds no backslash.
void AppendJsonPathArray(std::ostringstream& json, const char* field,
                         const std::vector<std::filesystem::path>& paths)
{
    json << "\"" << field << "\":[";
    bool first = true;
    for (const auto& p : paths)
    {
        if (!first)
            json << ",";
        first = false;
        json << "\"" << PathToUtf8(p) << "\"";
    }
    json << "],";
}

void AppendJsonSourceFiles(std::ostringstream& json, const std::vector<std::filesystem::path>& roots)
{
    json << "\"AllFiles\":[";
    bool first = true;
    const auto appendSource = [&json, &first](const std::filesystem::directory_entry& file) {
        if (file.path().extension() != ".cs")
            return;
        const std::string path = PathToUtf8(file.path());
        json << (first ? "\"" : ",\"") << path << "\"";
        first = false;
    };
    for (const auto& root : roots)
        VisitScriptFiles(root, appendSource);
    json << "],";
}

} // namespace

std::string ScriptSurfaceRequestField()
{
    std::string field = "\"ScriptSurface\":[";
    bool first = true;
    for (std::string_view assembly : ScriptingPaths::kScriptSurfaceAssemblyFileNames)
    {
        field += std::string(first ? "" : ",") + "\"" + std::string(assembly) + "\"";
        first = false;
    }
    return field + "],";
}

std::string BuildCompileServerRequestJson(const CompileServerRequestDesc& desc)
{
    std::ostringstream json;
    json << "{";
    json << "\"ProjectRoot\":\"" << PathToUtf8(desc.ProjectRoot) << "\",";
    if (!desc.AssemblyName.empty())
        json << "\"AssemblyName\":\"" << desc.AssemblyName << "\",";
    json << "\"Config\":\"" << desc.Config << "\",";
    json << "\"Tfm\":\"" << desc.Tfm << "\",";
    if (!desc.EngineBinDir.empty())
        json << "\"EngineBinDir\":\"" << PathToUtf8(desc.EngineBinDir) << "\",";
    json << ScriptSurfaceRequestField();
    if (!desc.References.empty())
        AppendJsonPathArray(json, "References", desc.References);
    if (!desc.Defines.empty())
    {
        json << "\"Defines\":[";
        bool first = true;
        for (const std::string& d : desc.Defines)
        {
            if (!first)
                json << ",";
            first = false;
            json << "\"" << d << "\"";
        }
        json << "],";
    }
    if (desc.AllowUnsafe)
        json << "\"AllowUnsafe\":true,";
    if (desc.ImplicitUsings)
        json << "\"ImplicitUsings\":true,";
    if (desc.Nullable)
        json << "\"Nullable\":true,";
    json << "\"ChangedFiles\":[],\"AffectedFiles\":[],";
    AppendJsonSourceFiles(json, desc.SourceRoots);
    json << "\"PreferredStrategy\":\"Full\",\"ForceFull\":true";
    json << "}";
    return json.str();
}

std::string DescribeCompileError(const CompileServerDiagnostic& error, const std::filesystem::path& projectRoot)
{
    const std::string text = std::format("error {}: {}", error.Code, error.MessageUtf8);
    // The server puts the project folder here when an error has no source file.
    const std::filesystem::path file = PathFromUtf8(error.FileUtf8);
    if (file.extension() != ".cs")
        return text;
    const std::filesystem::path inProject = RelativePathUnderRoot(file, projectRoot);
    return std::format("{}({},{}): {}", PathToUtf8(inProject.empty() ? file : inProject), error.Line, error.Column, text);
}

std::string GeneratePackageModuleCsprojXml(const PackageCodeModule& module,
                                           const std::filesystem::path& projectDir,
                                           const std::filesystem::path& outputDir,
                                           const std::filesystem::path& engineBinDir,
                                           const std::vector<std::filesystem::path>& dependencyAssemblyPaths)
{
    // Sources glob: csproj-relative when the module root sits inside the package
    // (always true for a discovered root) so the pair survives moving the
    // package; absolute otherwise.
    std::error_code ec;
    std::filesystem::path rel = std::filesystem::relative(module.RootDir, projectDir, ec);
    std::string includeRoot = PathToUtf8((!ec && !rel.empty()) ? rel : module.RootDir);
    if (!includeRoot.empty() && includeRoot.back() != '/')
        includeRoot += '/';
    std::string includeRootWin = includeRoot;
    for (char& ch : includeRootWin)
    {
        if (ch == '/')
            ch = '\\';
    }

    std::string engineBinDirStr = PathToUtf8(engineBinDir);
    if (!engineBinDirStr.empty() && engineBinDirStr.back() != '/')
        engineBinDirStr += '/';
    std::string outputDirStr = PathToUtf8(outputDir);
    if (!outputDirStr.empty() && outputDirStr.back() != '/')
        outputDirStr += '/';

    std::ostringstream xml;
    xml << "<Project Sdk=\"Microsoft.NET.Sdk\">\n";
    xml << "  <PropertyGroup>\n";
    xml << "    <TargetFramework>" << kScriptTargetFramework << "</TargetFramework>\n";
    xml << "    <OutputType>Library</OutputType>\n";
    xml << "    <AssemblyName>" << module.AssemblyName << "</AssemblyName>\n";
    xml << "    <RootNamespace>" << module.AssemblyName << "</RootNamespace>\n";
    // The language settings CompileServerRequestDesc sends on the live path.
    xml << "    <AllowUnsafeBlocks>true</AllowUnsafeBlocks>\n";
    xml << "    <ImplicitUsings>enable</ImplicitUsings>\n";
    xml << "    <Nullable>enable</Nullable>\n";
    xml << "    <EnableDefaultItems>false</EnableDefaultItems>\n";
    xml << "    <AppendTargetFrameworkToOutputPath>false</AppendTargetFrameworkToOutputPath>\n";
    xml << "    <AppendRuntimeIdentifierToOutputPath>false</AppendRuntimeIdentifierToOutputPath>\n";
    xml << "    <OutputPath>" << outputDirStr << "</OutputPath>\n";
    xml << "    <EngineBinDir Condition=\"'$(EngineBinDir)' == ''\">" << engineBinDirStr << "</EngineBinDir>\n";
    if (!module.Defines.empty())
    {
        xml << "    <DefineConstants>$(DefineConstants)";
        for (const std::string& d : module.Defines)
            xml << ";" << d;
        xml << "</DefineConstants>\n";
    }
    xml << "    <ProduceReferenceAssembly>false</ProduceReferenceAssembly>\n";
    xml << "    " << kGeneratorFailuresAreErrorsProperty << "\n";
    xml << "  </PropertyGroup>\n";
    xml << "  <ItemGroup>\n";
    // obj/bin are MSBuild output trees; their generated AssemblyInfo .cs files
    // must never join the compile (CS0579 duplicate attributes).
    xml << "    <Compile Include=\"" << includeRootWin << "**\\*.cs\" Exclude=\""
        << includeRootWin << "**\\obj\\**;" << includeRootWin << "**\\bin\\**\" />\n";
    xml << "  </ItemGroup>\n";

    // Engine ABI references, enumerated at generation time (same rationale as the
    // project-scripts csproj: reliable MSBuild resolution over item transforms).
    xml << "  <ItemGroup>\n";
    {
        int abiCount = 0;
        std::error_code iterEc;
        for (std::filesystem::directory_iterator it(engineBinDir, iterEc), end; !iterEc && it != end;
             it.increment(iterEc))
        {
            if (!it->is_regular_file())
                continue;
            const std::string fn = PathToUtf8(it->path().filename());
            if (ScriptingPaths::IsScriptSurfaceAssembly(fn))
            {
                xml << "    <Reference Include=\"" << fn.substr(0, fn.size() - 4) << "\">\n";
                xml << "      <HintPath>$(EngineBinDir)" << fn << "</HintPath>\n";
                xml << "      <Private>false</Private>\n";
                xml << "    </Reference>\n";
                ++abiCount;
            }
        }
        if (abiCount == 0)
        {
            Logger::Log::Warning("[Packages] no GameEngine.*.ABI.dll found in '{}' while generating the csproj "
                                 "for package module '{}'",
                                 PathToUtf8(engineBinDir), module.AssemblyName);
        }
    }
    xml << "  </ItemGroup>\n";
    // Scripting.Runtime (GameSystemRunner in source-generated code).
    xml << "  <ItemGroup Condition=\"Exists('$(EngineBinDir)GameEngine.Scripting.Runtime.dll')\">\n";
    xml << "    <Reference Include=\"GameEngine.Scripting.Runtime\">\n";
    xml << "      <HintPath>$(EngineBinDir)GameEngine.Scripting.Runtime.dll</HintPath>\n";
    xml << "      <Private>false</Private>\n";
    xml << "    </Reference>\n";
    xml << "  </ItemGroup>\n";
    // Editor-kind modules compile against the editor scripts assembly.
    if (module.Kind == PackageModuleRecord::ModuleKind::Editor)
    {
        xml << "  <ItemGroup Condition=\"Exists('$(EngineBinDir)GameEngine.Editor.dll')\">\n";
        xml << "    <Reference Include=\"GameEngine.Editor\">\n";
        xml << "      <HintPath>$(EngineBinDir)GameEngine.Editor.dll</HintPath>\n";
        xml << "      <Private>false</Private>\n";
        xml << "    </Reference>\n";
        xml << "  </ItemGroup>\n";
    }
    // Dependency package assemblies.
    if (!dependencyAssemblyPaths.empty())
    {
        xml << "  <ItemGroup>\n";
        for (const auto& dep : dependencyAssemblyPaths)
        {
            xml << "    <Reference Include=\"" << PathToUtf8(dep.stem()) << "\">\n";
            xml << "      <HintPath>" << PathToUtf8(dep) << "</HintPath>\n";
            xml << "      <Private>false</Private>\n";
            xml << "    </Reference>\n";
        }
        xml << "  </ItemGroup>\n";
    }
    // Source generator (component schemas + entity-system registration hubs).
    xml << "  <ItemGroup Condition=\"Exists('$(EngineBinDir)SourceGenerators/EntitySystemGenerator.dll')\">\n";
    xml << "    <Analyzer Include=\"$(EngineBinDir)SourceGenerators/EntitySystemGenerator.dll\" />\n";
    xml << "  </ItemGroup>\n";
    xml << "</Project>\n";
    return xml.str();
}

} // namespace GameEngine
