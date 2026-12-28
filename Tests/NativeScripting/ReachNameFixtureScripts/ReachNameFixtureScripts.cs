// A stand-in for a game's C# scripts: it names the ocean through the binding's type and screen-space reflections
// through a string. MaterialVariantCookToolTests searches the compiled assembly.
using GameEngine.Scripting;

public static class ReachNameFixtureScripts
{
    public static System.Type Ocean() => typeof(OceanSurface);

    public static string Reflections() => "ScreenSpaceReflectionsEffect";
}
