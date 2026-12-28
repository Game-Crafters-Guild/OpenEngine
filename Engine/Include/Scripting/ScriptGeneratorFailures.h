#pragma once

namespace GameEngine
{

/// Fails the build of a generated C# project when its source generator did not load (CS8032, CS8034) or threw, in its
/// start (CS8784) or in a run (CS8785): Roslyn only warns, and the assembly then has no systems. The compile server
/// fails for the same reasons (LoadGenerators, s_GeneratorFailuresAreErrors in Managed/CompileServerHost/Program.cs).
inline constexpr const char kGeneratorFailuresAreErrorsProperty[] =
    "<WarningsAsErrors>$(WarningsAsErrors);CS8032;CS8034;CS8784;CS8785</WarningsAsErrors>";

} // namespace GameEngine
