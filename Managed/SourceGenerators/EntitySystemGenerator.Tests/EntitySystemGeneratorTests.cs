#nullable enable

using System.Collections.Immutable;
using System.Numerics;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text.RegularExpressions;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.CSharp;
using Xunit;

namespace GameEngine.SourceGenerators.Tests;

public class EntitySystemGeneratorTests
{
    /// <summary>
    /// Stub source that provides the minimal types the generator resolves by metadata name:
    /// IEntitySystem, IComponent, WithoutAttribute,
    /// GameSystemRunner, Ecs, ChunkQueryNative, WorldHandle.
    /// These are not functional — just enough to satisfy Roslyn symbol resolution.
    /// </summary>
    private const string StubSource = """
        using System;
        using System.Runtime.InteropServices;

        namespace GameEngine.Scripting
        {
            public interface IEntitySystem
            {
                int Order => 0;
                bool Enabled => true;
            }

            public interface IComponent { }

            [AttributeUsage(AttributeTargets.Struct, AllowMultiple = false, Inherited = false)]
            public sealed class BuiltInComponentAttribute : Attribute
            {
                public string NativeName { get; }
                public BuiltInComponentAttribute(string nativeName)
                {
                    NativeName = nativeName;
                }
            }

            [AttributeUsage(AttributeTargets.Struct, AllowMultiple = false, Inherited = false)]
            public sealed class WithoutAttribute : Attribute
            {
                public Type[] ExcludedTypes { get; }
                public WithoutAttribute(params Type[] excludedTypes)
                {
                    ExcludedTypes = excludedTypes ?? Array.Empty<Type>();
                }
            }

            public readonly struct ReadOnlyOptional<T> where T : unmanaged
            {
                private readonly T _value;
                private readonly bool _hasValue;
                public bool HasValue => _hasValue;
                public T Value => _hasValue ? _value : throw new InvalidOperationException();
                public T GetValueOrDefault() => _value;
                public T GetValueOrDefault(T defaultValue) => _hasValue ? _value : defaultValue;
                public ReadOnlyOptional(T value) { _value = value; _hasValue = true; }
                public static ReadOnlyOptional<T> None => default;
            }

            [AttributeUsage(AttributeTargets.Struct | AttributeTargets.Class, AllowMultiple = true)]
            public sealed class AfterAttribute : Attribute
            {
                public Type SystemType { get; }
                public AfterAttribute(Type systemType) { SystemType = systemType; }
            }

            [AttributeUsage(AttributeTargets.Struct | AttributeTargets.Class, AllowMultiple = true)]
            public sealed class BeforeAttribute : Attribute
            {
                public Type SystemType { get; }
                public BeforeAttribute(Type systemType) { SystemType = systemType; }
            }
        }

        namespace GameEngine.Scripting
        {
            public abstract class GameSystem
            {
                public virtual int Order => 0;
                public virtual void OnUpdate(float deltaTime) { }
            }
        }

        namespace GameEngine.Scripting.Runtime
        {
            public static class GameSystemRunner
            {
                public static void RegisterEntitySystem(string name, int order,
                    Action<ulong, float> execute, Action destroy,
                    string[]? runAfter = null, string[]? runBefore = null) { }
                public static void RegisterGameSystem(string name,
                    Func<GameEngine.Scripting.GameSystem> factory, int order,
                    string[]? runAfter = null, string[]? runBefore = null) { }
            }
        }

        namespace GameEngine.ECS
        {
            public static class Ecs
            {
                public static ulong RegisterBlobComponent(string name, uint sizeBytes) => 0;
                public static ulong GetComponentTypeIdByName(string nativeName) => 0;
                public static ulong RegisterComponentSchema(string name, uint sizeBytes, ComponentFieldDesc[] fields) => 0;
            }

            public enum ComponentFieldType : ushort
            {
                Unknown = 0, Bool = 1, Int8 = 2, Int16 = 3, Int32 = 4, Int64 = 5,
                UInt8 = 6, UInt16 = 7, UInt32 = 8, UInt64 = 9, Float = 10, Double = 11,
                Vec2 = 12, Vec3 = 13, Vec4 = 14, Quat = 15, Mat4 = 16, Color = 17,
                AssetGuid = 18, EntityHandle = 19, String = 20, Bytes = 21, RenderLayerMask = 22,
                WorldPosition = 23,
            }

            public readonly struct ComponentFieldDesc
            {
                public readonly string Name;
                public readonly uint Offset;
                public readonly uint Size;
                public readonly ComponentFieldType Type;
                public readonly ushort AssetCategory;
                public ComponentFieldDesc(string name, uint offset, uint size, ComponentFieldType type, ushort assetCategory = 0)
                {
                    Name = name; Offset = offset; Size = size; Type = type; AssetCategory = assetCategory;
                }
            }
        }

        namespace GameEngine.ECS.Internal
        {
            public static class ChunkQueryNative
            {
                public static ulong CreateCachedQuery(ulong worldHandle,
                    ReadOnlySpan<ulong> required, ReadOnlySpan<ulong> excluded) => 0;
                public static void DestroyCachedQuery(ulong queryHandle) { }
                public static void ResetQuery(ulong queryHandle, out int archetypeCount)
                    { archetypeCount = 0; }
                public static void GetArchetypeInfo(ulong queryHandle, int archetypeIndex,
                    out int entityCount, out int chunkCount)
                    { entityCount = 0; chunkCount = 0; }
                public static Span<T> GetChunkSpan<T>(ulong queryHandle,
                    int archetypeIndex, int chunkIndex, ulong componentTypeId) where T : unmanaged
                    => Span<T>.Empty;
                public static ReadOnlySpan<T> GetChunkReadOnlySpan<T>(ulong queryHandle,
                    int archetypeIndex, int chunkIndex, ulong componentTypeId) where T : unmanaged
                    => ReadOnlySpan<T>.Empty;
                public static ReadOnlySpan<Entity> GetChunkEntities(ulong queryHandle,
                    int archetypeIndex, int chunkIndex)
                    => ReadOnlySpan<Entity>.Empty;
                public static bool ArchetypeHasComponent(ulong queryHandle,
                    int archetypeIndex, ulong componentTypeId) => false;
                public static unsafe Entity CreateEntityRaw(ulong worldHandle) => default;
                public static unsafe void DeferCommand(ulong worldHandle, uint commandType,
                    Entity entity, ulong componentTypeId, void* data, uint dataLen) { }
                public static Span<T> GetComponentSlice<T>(ulong queryHandle,
                    int archetypeIndex, ulong componentTypeId, int entityOffset) where T : unmanaged
                    => Span<T>.Empty;
                public static ReadOnlySpan<T> GetComponentSliceReadOnly<T>(ulong queryHandle,
                    int archetypeIndex, ulong componentTypeId, int entityOffset) where T : unmanaged
                    => ReadOnlySpan<T>.Empty;
            }
        }

        namespace GameEngine.ECS
        {
            public readonly struct ComponentType<T> where T : unmanaged
            {
                public static ulong CachedId => 0;
            }
        }

        namespace GameEngine
        {
            public readonly struct Entity
            {
                public Entity(uint id) { Id = id; }
                public uint Id { get; }
            }
        }

        namespace GameEngine.Scripting
        {
            public unsafe struct EntityCommands
            {
                internal ulong WorldHandle;
                public EntityCommands(ulong worldHandle) { WorldHandle = worldHandle; }
                public Entity CreateEntity() => default;
                public void DestroyEntity(Entity entity) { }
                public void AddComponent<T>(Entity entity, in T component) where T : unmanaged, IComponent { }
                public void RemoveComponent<T>(Entity entity) where T : unmanaged, IComponent { }
                public void SetComponent<T>(Entity entity, in T component) where T : unmanaged, IComponent { }
            }

            [StructLayout(LayoutKind.Sequential, Size = 16)]
            public readonly struct AssetGuid
            {
                private readonly byte m_First;
            }

            [StructLayout(LayoutKind.Sequential, Size = 16)]
            public readonly struct PrefabRef
            {
                public readonly AssetGuid Guid;
            }

            public sealed class AiInputAttribute : Attribute
            {
                public AiInputAttribute(string name) { Name = name; }
                public string Name { get; }
                public string Caption { get; set; } = "";
                public string Unit { get; set; } = "";
            }

            public sealed class AiConditionAttribute : Attribute
            {
                public AiConditionAttribute(string name) { Name = name; }
                public string Name { get; }
            }

            public sealed class AiEventAttribute : Attribute
            {
                public AiEventAttribute(string name) { Name = name; }
                public string Name { get; }
            }

            public sealed class AiTaskAttribute : Attribute
            {
                public AiTaskAttribute(string name) { Name = name; }
                public string Name { get; }
            }

            public sealed class AiCommandAttribute : Attribute
            {
                public AiCommandAttribute(string name) { Name = name; }
                public string Name { get; }
            }

            [AttributeUsage(AttributeTargets.Field, Inherited = false)]
            public sealed class AiArgumentAttribute : Attribute
            {
                public AiArgumentAttribute(string name) { Name = name; }
                public string Name { get; }
                public string Caption { get; set; } = "";
                public string Unit { get; set; } = "";
                public object? Default { get; set; }
            }

            public enum AiTaskStatus : byte { Running, Succeeded, Failed }
            public enum AiTaskExitReason : byte { Completed, Failed, Preempted, Reloaded }

            public readonly ref struct AiTaskContext
            {
                public Entity Agent => default;
                public uint Tick => 0;
                public bool PostEvent(string eventName, Entity target, uint payload0 = 0, uint payload1 = 0) => false;
            }

            public readonly unsafe ref struct AiTaskCalls
            {
                private readonly uint* m_Memory;
                public int Count => 0;
                public ref TMemory Memory<TMemory>(int index) where TMemory : unmanaged => ref *(TMemory*)m_Memory;
                public AiTaskContext Context(int index) => default;
                public AiTaskExitReason Reason(int index) => default;
                public void SetResult(int index, AiTaskStatus status) { }
                public ref readonly TArguments Arguments<TArguments>(int index) where TArguments : unmanaged =>
                    ref *(TArguments*)m_Memory;
            }

            public enum AiArgumentType : uint { Number, WholeNumber, Vector3, Asset, Entity }

            public delegate void AiInputBatch(ReadOnlySpan<Entity> agents, Span<float> values);
            public delegate void AiConditionBatch(ReadOnlySpan<Entity> agents, ReadOnlySpan<byte> arguments,
                int argumentStride, Span<bool> holds);
            public delegate void AiTaskBatch(AiTaskCalls calls);

            public readonly unsafe ref struct AiCommandCalls
            {
                private readonly byte* m_Data;
                public int Count => 0;
                public Entity Agent(int index) => default;
                public bool IsAgentAlive(int index) => false;
                public ref readonly TData Data<TData>(int index) where TData : unmanaged => ref *(TData*)m_Data;
            }

            public delegate void AiCommandBatch(AiCommandCalls calls);

            public static class AiScriptNames
            {
                public static void RegisterInput(Type owner, string name, string caption, string unit, AiInputBatch batch) { }
                public static void RegisterCondition(Type owner, string name, AiArgumentType[] argumentTypes,
                    AiArgumentAttribute[] arguments, int argumentBytes, AiConditionBatch batch) { }
                public static void RegisterTask(Type owner, string name, int memoryBytes,
                    AiArgumentType[] argumentTypes, AiArgumentAttribute[] arguments, int argumentBytes,
                    AiTaskBatch enter, AiTaskBatch tick, AiTaskBatch exit) { }
                public static void RegisterEvent(Type owner, string name) { }
                public static void ReportException(Type owner, string kind, string name, Exception exception) { }
                public static void ReportTaskException(Type owner, string name, string method, Exception exception) { }
                public static void RegisterCommand(Type owner, string name, Type? dataType, int dataSize,
                    AiCommandBatch batch) { }
                public static void ReportCommandException(Type owner, string name, Exception exception) { }
            }
        }
        """;

    /// <summary>
    /// Creates a Roslyn compilation of the supplied user source and the stub types. With
    /// <paramref name="stubsInOwnAssembly"/>, the stubs are a referenced assembly, as the engine is to a game,
    /// so the generated code sees only their public members. <paramref name="librarySource"/>, when given, is one more
    /// referenced assembly, as a library of the game is.
    /// </summary>
    private static CSharpCompilation CreateCompilation(string userSource, bool stubsInOwnAssembly = false,
        string? librarySource = null)
    {

        // Gather the minimal set of runtime references needed for compilation.
        var references = new List<MetadataReference>();

        // System.Runtime (for Object, Attribute, Span<T>, etc.)
        var trustedAssemblies = ((string?)AppContext.GetData("TRUSTED_PLATFORM_ASSEMBLIES") ?? "")
            .Split(Path.PathSeparator, StringSplitOptions.RemoveEmptyEntries);

        var neededAssemblies = new HashSet<string>(StringComparer.OrdinalIgnoreCase)
        {
            "System.Runtime",
            "System.Runtime.InteropServices",
            "netstandard",
            "System.Private.CoreLib",
            "System.Memory",
            "System.Numerics.Vectors", // schema tests use System.Numerics.Vector2/3/4 + Quaternion
        };

        foreach (var path in trustedAssemblies)
        {
            var fileName = Path.GetFileNameWithoutExtension(path);
            if (neededAssemblies.Contains(fileName))
                references.Add(MetadataReference.CreateFromFile(path));
        }

        var options = new CSharpCompilationOptions(OutputKind.DynamicallyLinkedLibrary, allowUnsafe: true);
        if (librarySource != null)
            references.Add(EmitReference("GameLibrary", CSharpSyntaxTree.ParseText(librarySource), references, options));
        var stubTree = CSharpSyntaxTree.ParseText(StubSource, path: "Stubs.cs");
        var userTree = CSharpSyntaxTree.ParseText(userSource, path: "UserCode.cs");
        if (!stubsInOwnAssembly)
            return CSharpCompilation.Create("TestAssembly", new[] { stubTree, userTree }, references, options);

        references.Add(EmitReference("GameEngine.Scripting.ABI", stubTree, references, options));
        return CSharpCompilation.Create("TestAssembly", new[] { userTree }, references, options);
    }

    // The image of the assembly `name` that `tree` compiles to, as a reference.
    private static MetadataReference EmitReference(string name, SyntaxTree tree, IEnumerable<MetadataReference> references,
        CSharpCompilationOptions options)
    {
        var compilation = CSharpCompilation.Create(name, new[] { tree }, references, options);
        using var image = new MemoryStream();
        var emitted = compilation.Emit(image);
        if (!emitted.Success)
            throw new InvalidOperationException(name + " does not compile: " + string.Join("; ", emitted.Diagnostics));
        return MetadataReference.CreateFromImage(image.ToArray());
    }

    /// <summary>
    /// Runs the EntitySystemGenerator against the given user source and returns the
    /// output compilation, generated syntax trees, and diagnostics.
    /// </summary>
    private static (Compilation OutputCompilation, ImmutableArray<SyntaxTree> GeneratedTrees,
        ImmutableArray<Diagnostic> Diagnostics)
        RunGenerator(string userSource, bool stubsInOwnAssembly = false, string? librarySource = null)
    {
        var compilation = CreateCompilation(userSource, stubsInOwnAssembly, librarySource);
        var generator = new EntitySystemGenerator();
        GeneratorDriver driver = CSharpGeneratorDriver.Create(generator);
        driver = driver.RunGeneratorsAndUpdateCompilation(
            compilation, out var outputCompilation, out var diagnostics);

        // The per-assembly component schema hub (__ComponentSchemas.g.cs) is emitted for
        // any compilation containing IComponent structs. It is asserted by the dedicated
        // schema tests (via RunGeneratorSchemaHub); the system/game-system tests here
        // assert the per-system trees, so filter the hub out of their view.
        var generatedTrees = outputCompilation.SyntaxTrees
            .Except(compilation.SyntaxTrees)
            .Where(t => !t.FilePath.EndsWith("__ComponentSchemas.g.cs", StringComparison.Ordinal))
            .ToImmutableArray();

        return (outputCompilation, generatedTrees, diagnostics);
    }

    /// <summary>
    /// Runs the generator and returns the component schema hub's source text (empty
    /// string when no hub was emitted) plus the full compilation and diagnostics.
    /// </summary>
    private static (Compilation OutputCompilation, string HubText,
        ImmutableArray<Diagnostic> Diagnostics)
        RunGeneratorSchemaHub(string userSource, bool stubsInOwnAssembly = false)
    {
        var compilation = CreateCompilation(userSource, stubsInOwnAssembly);
        var generator = new EntitySystemGenerator();
        GeneratorDriver driver = CSharpGeneratorDriver.Create(generator);
        driver = driver.RunGeneratorsAndUpdateCompilation(
            compilation, out var outputCompilation, out var diagnostics);

        var hub = outputCompilation.SyntaxTrees
            .Except(compilation.SyntaxTrees)
            .FirstOrDefault(t => t.FilePath.EndsWith("__ComponentSchemas.g.cs", StringComparison.Ordinal));

        return (outputCompilation, hub?.GetText().ToString() ?? string.Empty, diagnostics);
    }

    /// <summary>
    /// Helper: asserts a specific diagnostic ID is present with the expected severity.
    /// </summary>
    private static void AssertDiagnostic(
        ImmutableArray<Diagnostic> diagnostics, string id, DiagnosticSeverity severity)
    {
        var match = diagnostics.FirstOrDefault(d => d.Id == id);
        Assert.NotNull(match);
        Assert.Equal(severity, match!.Severity);
    }

    /// <summary>
    /// Helper: asserts no diagnostic with the given ID is present.
    /// </summary>
    private static void AssertNoDiagnostic(ImmutableArray<Diagnostic> diagnostics, string id)
    {
        var match = diagnostics.FirstOrDefault(d => d.Id == id);
        Assert.Null(match);
    }

    // ------------------------------------------------------------------
    // 1. SingleComponentSystem
    // ------------------------------------------------------------------
    [Fact]
    public void SingleComponentSystem_GeneratesRegisterExecuteDestroy()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent
                {
                    public float Value;
                }

                public partial struct HealthDecaySystem : IEntitySystem
                {
                    public void Execute(ref Health health, float deltaTime)
                    {
                        health.Value -= 1.0f * deltaTime;
                    }
                }
            }
            """;

        var (outputCompilation, generatedTrees, diagnostics) = RunGenerator(source);

        // Should produce exactly one generated file.
        Assert.Single(generatedTrees);

        var generatedText = generatedTrees[0].GetText().ToString();

        // Verify key generated members exist.
        Assert.Contains("__RegisterSystem", generatedText);
        Assert.Contains("__Execute", generatedText);
        Assert.Contains("__Destroy", generatedText);

        // Verify it registers the component type.
        Assert.Contains("Ecs.RegisterBlobComponent(", generatedText);
        Assert.Contains("\"TestGame.Health\"", generatedText);

        // Verify it calls GetChunkSpan (mutable, because ref).
        Assert.Contains("GetChunkSpan<TestGame.Health>", generatedText);

        // Verify it calls GameSystemRunner.RegisterEntitySystem.
        Assert.Contains("GameSystemRunner.RegisterEntitySystem(", generatedText);

        // Should have partial struct in correct namespace.
        Assert.Contains("namespace TestGame", generatedText);
        Assert.Contains("partial struct HealthDecaySystem", generatedText);

        // No errors from the generator.
        Assert.DoesNotContain(diagnostics,
            d => d.Severity == DiagnosticSeverity.Error && d.Id.StartsWith("GE"));
    }

    // ------------------------------------------------------------------
    // 2. MultipleComponents — ref and in produce different spans
    // ------------------------------------------------------------------
    [Fact]
    public void MultipleComponents_ProducesCorrectSpanTypes()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Position : IComponent { public float X, Y, Z; }

                [StructLayout(LayoutKind.Sequential)]
                public struct Velocity : IComponent { public float X, Y, Z; }

                public partial struct MovementSystem : IEntitySystem
                {
                    public void Execute(ref Position pos, in Velocity vel, float deltaTime)
                    {
                        pos.X += vel.X * deltaTime;
                    }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        Assert.Single(generatedTrees);
        var text = generatedTrees[0].GetText().ToString();

        // Position is ref → mutable GetChunkSpan.
        Assert.Contains("GetChunkSpan<TestGame.Position>", text);
        // Velocity is in → GetChunkReadOnlySpan.
        Assert.Contains("GetChunkReadOnlySpan<TestGame.Velocity>", text);

        // Execute call uses ref for Position and in for Velocity.
        Assert.Contains("ref __span_TestGame_Position[__i]", text);
        Assert.Contains("in __span_TestGame_Velocity[__i]", text);

        // Both type IDs are registered.
        Assert.Contains("__typeId_TestGame_Position", text);
        Assert.Contains("__typeId_TestGame_Velocity", text);

        Assert.DoesNotContain(diagnostics,
            d => d.Severity == DiagnosticSeverity.Error && d.Id.StartsWith("GE"));
    }

    // ------------------------------------------------------------------
    // 3. WithEntity — passes the chunk's entity at each row
    // ------------------------------------------------------------------
    [Fact]
    public void WithEntity_PassesTheChunkEntity()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent { public float Value; }

                public partial struct EntityIdSystem : IEntitySystem
                {
                    public void Execute(ref Health health, Entity entity, float deltaTime)
                    {
                    }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        Assert.Single(generatedTrees);
        var text = generatedTrees[0].GetText().ToString();

        // Should call GetChunkEntities.
        Assert.Contains("GetChunkEntities", text);
        // Should pass the chunk's entity at __i to the Execute call, as the chunk holds it.
        Assert.Contains("__entities[__i]", text);
        Assert.DoesNotContain("new global::GameEngine.Entity(", text);

        Assert.DoesNotContain(diagnostics,
            d => d.Severity == DiagnosticSeverity.Error && d.Id.StartsWith("GE"));
    }

    // ------------------------------------------------------------------
    // 4. WithExcludedComponents — [Without] includes excluded type IDs
    // ------------------------------------------------------------------
    [Fact]
    public void WithExcludedComponents_IncludesExcludedTypeIds()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Position : IComponent { public float X, Y, Z; }

                [StructLayout(LayoutKind.Sequential)]
                public struct Static : IComponent { public byte Marker; }

                [Without(typeof(Static))]
                public partial struct MoveOnlyDynamic : IEntitySystem
                {
                    public void Execute(ref Position pos, float deltaTime)
                    {
                    }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        Assert.Single(generatedTrees);
        var text = generatedTrees[0].GetText().ToString();

        // Should register the excluded component type.
        Assert.Contains("__typeId_Excluded_TestGame_Static", text);
        // Should include excluded IDs in query creation.
        Assert.Contains("__exc", text);
        Assert.Contains("CreateCachedQuery(worldHandle, __req, __exc)", text);

        Assert.DoesNotContain(diagnostics,
            d => d.Severity == DiagnosticSeverity.Error && d.Id.StartsWith("GE"));
    }

    // ------------------------------------------------------------------
    // 5. DiagnosticGE0001 — non-partial struct produces error
    // ------------------------------------------------------------------
    [Fact]
    public void DiagnosticGE0001_NotPartial()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent { public float Value; }

                public struct NotPartialSystem : IEntitySystem
                {
                    public void Execute(ref Health health, float deltaTime) { }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        AssertDiagnostic(diagnostics, "GE0001", DiagnosticSeverity.Error);
        // No source should be generated when there's an error.
        Assert.Empty(generatedTrees);
    }

    // ------------------------------------------------------------------
    // 6. DiagnosticGE0002 — no Execute method
    // ------------------------------------------------------------------
    [Fact]
    public void DiagnosticGE0002_NoExecute()
    {
        const string source = """
            using GameEngine.Scripting;

            namespace TestGame
            {
                public partial struct EmptySystem : IEntitySystem
                {
                    // No Execute method at all.
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        AssertDiagnostic(diagnostics, "GE0002", DiagnosticSeverity.Error);
        Assert.Empty(generatedTrees);
    }

    // ------------------------------------------------------------------
    // 7. DiagnosticGE0012 — component passed by value
    // ------------------------------------------------------------------
    [Fact]
    public void DiagnosticGE0012_ComponentByValue()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent { public float Value; }

                public partial struct BadSystem : IEntitySystem
                {
                    public void Execute(Health health, float deltaTime) { }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        AssertDiagnostic(diagnostics, "GE0012", DiagnosticSeverity.Error);
        Assert.Empty(generatedTrees);
    }

    // ------------------------------------------------------------------
    // 8. DiagnosticGE0008 — multiple Execute overloads
    // ------------------------------------------------------------------
    [Fact]
    public void DiagnosticGE0008_MultipleExecute()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent { public float Value; }

                [StructLayout(LayoutKind.Sequential)]
                public struct Position : IComponent { public float X, Y, Z; }

                public partial struct OverloadedSystem : IEntitySystem
                {
                    public void Execute(ref Health health, float deltaTime) { }
                    public void Execute(ref Position pos, float deltaTime) { }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        AssertDiagnostic(diagnostics, "GE0008", DiagnosticSeverity.Error);
        Assert.Empty(generatedTrees);
    }

    // ------------------------------------------------------------------
    // 9. NamespaceCollisionHandled — same short name, different namespaces
    // ------------------------------------------------------------------
    [Fact]
    public void NamespaceCollisionHandled_ProducesUniqueFieldNames()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace Physics
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Position : IComponent { public float X, Y, Z; }
            }

            namespace Graphics
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Position : IComponent { public float X, Y, Z; }
            }

            namespace TestGame
            {
                public partial struct DualPositionSystem : IEntitySystem
                {
                    public void Execute(ref Physics.Position physPos, ref Graphics.Position gfxPos, float deltaTime)
                    {
                    }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        Assert.Single(generatedTrees);
        var text = generatedTrees[0].GetText().ToString();

        // Should have distinct mangled field names for each namespace.
        Assert.Contains("__typeId_Physics_Position", text);
        Assert.Contains("__typeId_Graphics_Position", text);

        // Both must appear as separate registrations.
        Assert.Contains("\"Physics.Position\"", text);
        Assert.Contains("\"Graphics.Position\"", text);

        // Both spans should be generated with distinct names.
        Assert.Contains("__span_Physics_Position", text);
        Assert.Contains("__span_Graphics_Position", text);

        Assert.DoesNotContain(diagnostics,
            d => d.Severity == DiagnosticSeverity.Error && d.Id.StartsWith("GE"));
    }

    // ------------------------------------------------------------------
    // 10. AllReadOnlyComponents — only `in` params, count reads from ReadOnlySpan
    // ------------------------------------------------------------------
    [Fact]
    public void AllReadOnlyComponents_UsesReadOnlySpanForCount()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Position : IComponent { public float X, Y, Z; }

                [StructLayout(LayoutKind.Sequential)]
                public struct Velocity : IComponent { public float X, Y, Z; }

                public partial struct ReadOnlySystem : IEntitySystem
                {
                    public void Execute(in Position pos, in Velocity vel, float deltaTime)
                    {
                    }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        Assert.Single(generatedTrees);
        var text = generatedTrees[0].GetText().ToString();

        // Both components should use GetChunkReadOnlySpan (not mutable GetChunkSpan).
        Assert.Contains("GetChunkReadOnlySpan<TestGame.Position>", text);
        Assert.Contains("GetChunkReadOnlySpan<TestGame.Velocity>", text);
        Assert.DoesNotContain("GetChunkSpan<TestGame.Position>", text);
        Assert.DoesNotContain("GetChunkSpan<TestGame.Velocity>", text);

        // __count reads from a ReadOnlySpan which has .Length.
        Assert.Contains("__count = __span_TestGame_Position.Length;", text);

        // Execute call uses `in` for both.
        Assert.Contains("in __span_TestGame_Position[__i]", text);
        Assert.Contains("in __span_TestGame_Velocity[__i]", text);

        Assert.DoesNotContain(diagnostics,
            d => d.Severity == DiagnosticSeverity.Error && d.Id.StartsWith("GE"));
    }

    // ------------------------------------------------------------------
    // 11. CustomOrder — Order property passes through to RegisterEntitySystem
    // ------------------------------------------------------------------
    [Fact]
    public void CustomOrder_PassesOrderToRegister()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent { public float Value; }

                public partial struct OrderedSystem : IEntitySystem
                {
                    public int Order => 5;

                    public void Execute(ref Health health, float deltaTime)
                    {
                        health.Value -= deltaTime;
                    }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        Assert.Single(generatedTrees);
        var text = generatedTrees[0].GetText().ToString();

        // RegisterEntitySystem should receive 5 as the order argument.
        // The generated pattern is: "FullName",\n            5,
        Assert.Contains("5,", text);

        // Verify it's specifically in the RegisterEntitySystem call context.
        Assert.Contains("GameSystemRunner.RegisterEntitySystem(", text);

        // Double-check: should NOT contain "0," as the order line.
        // The order line comes right after the system name line.
        var lines = text.Split('\n');
        bool foundRegisterCall = false;
        for (int i = 0; i < lines.Length; i++)
        {
            if (lines[i].Contains("GameSystemRunner.RegisterEntitySystem("))
            {
                foundRegisterCall = true;
                // Next line is the name, line after is the order.
                Assert.Contains("5", lines[i + 2]);
                break;
            }
        }
        Assert.True(foundRegisterCall, "Should have found RegisterEntitySystem call");

        Assert.DoesNotContain(diagnostics,
            d => d.Severity == DiagnosticSeverity.Error && d.Id.StartsWith("GE"));
    }

    // ------------------------------------------------------------------
    // 12. GlobalNamespaceSystem — no namespace block in generated code
    // ------------------------------------------------------------------
    [Fact]
    public void GlobalNamespaceSystem_NoNamespaceBlock()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            [StructLayout(LayoutKind.Sequential)]
            public struct Health : IComponent { public float Value; }

            public partial struct GlobalSystem : IEntitySystem
            {
                public void Execute(ref Health health, float deltaTime)
                {
                    health.Value -= deltaTime;
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        Assert.Single(generatedTrees);
        var text = generatedTrees[0].GetText().ToString();

        // Should NOT contain a namespace block.
        Assert.DoesNotContain("namespace ", text.Split('\n')
            .Where(l => !l.TrimStart().StartsWith("using "))
            .Aggregate("", (acc, l) => acc + l + "\n"));

        // Should still have the partial struct declaration at top level.
        Assert.Contains("partial struct GlobalSystem", text);
        Assert.Contains("__RegisterSystem", text);
        Assert.Contains("__Execute", text);
        Assert.Contains("__Destroy", text);

        Assert.DoesNotContain(diagnostics,
            d => d.Severity == DiagnosticSeverity.Error && d.Id.StartsWith("GE"));
    }

    // ------------------------------------------------------------------
    // 13. DiagnosticGE0006 — Execute with only deltaTime, no component params
    // ------------------------------------------------------------------
    [Fact]
    public void DiagnosticGE0006_NoComponentParams()
    {
        const string source = """
            using GameEngine.Scripting;

            namespace TestGame
            {
                public partial struct NoComponentSystem : IEntitySystem
                {
                    public void Execute(float deltaTime) { }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        AssertDiagnostic(diagnostics, "GE0006", DiagnosticSeverity.Error);
        Assert.Empty(generatedTrees);
    }

    // ------------------------------------------------------------------
    // 14. DiagnosticGE0010 — static Execute method
    // ------------------------------------------------------------------
    [Fact]
    public void DiagnosticGE0010_StaticExecute()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent { public float Value; }

                public partial struct StaticExecuteSystem : IEntitySystem
                {
                    public static void Execute(ref Health health, float deltaTime) { }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        AssertDiagnostic(diagnostics, "GE0010", DiagnosticSeverity.Error);
        Assert.Empty(generatedTrees);
    }

    // ------------------------------------------------------------------
    // 15. DiagnosticGE0013 — nested struct
    // ------------------------------------------------------------------
    [Fact]
    public void DiagnosticGE0013_NestedStruct()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent { public float Value; }

                public class Outer
                {
                    public partial struct NestedSystem : IEntitySystem
                    {
                        public void Execute(ref Health health, float deltaTime) { }
                    }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        AssertDiagnostic(diagnostics, "GE0013", DiagnosticSeverity.Error);
        Assert.Empty(generatedTrees);
    }

    // ------------------------------------------------------------------
    // 16. GeneratedCodeCompiles — generated output has zero compilation errors
    // ------------------------------------------------------------------
    [Fact]
    public void GeneratedCodeCompiles_NoCompilationErrors()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Position : IComponent { public float X, Y, Z; }

                [StructLayout(LayoutKind.Sequential)]
                public struct Velocity : IComponent { public float X, Y, Z; }

                public partial struct PhysicsSystem : IEntitySystem
                {
                    public void Execute(ref Position pos, in Velocity vel, float deltaTime)
                    {
                        pos.X += vel.X * deltaTime;
                        pos.Y += vel.Y * deltaTime;
                        pos.Z += vel.Z * deltaTime;
                    }
                }
            }
            """;

        var (outputCompilation, generatedTrees, diagnostics) = RunGenerator(source);

        // Generator should not have reported errors.
        Assert.DoesNotContain(diagnostics,
            d => d.Severity == DiagnosticSeverity.Error && d.Id.StartsWith("GE"));

        // Should have generated code.
        Assert.Single(generatedTrees);

        // The output compilation (user source + stubs + generated code) should compile
        // without any errors.
        var compilationErrors = outputCompilation.GetDiagnostics()
            .Where(d => d.Severity == DiagnosticSeverity.Error)
            .ToList();

        Assert.Empty(compilationErrors);
    }

    // ==================================================================
    // GameSystem source generation tests
    // ==================================================================

    // ------------------------------------------------------------------
    // 17. GameSystem_GeneratesRegistration
    // ------------------------------------------------------------------
    [Fact]
    public void GameSystem_GeneratesRegistration()
    {
        const string source = """
            using GameEngine.Scripting;

            namespace MyGame
            {
                public partial class WaveSpawner : GameSystem
                {
                    public override void OnUpdate(float deltaTime) { }
                }
            }
            """;

        var (outputCompilation, generatedTrees, diagnostics) = RunGenerator(source);

        // Should produce exactly one generated file for the GameSystem.
        Assert.Single(generatedTrees);

        var generatedText = generatedTrees[0].GetText().ToString();

        // Verify key generated members exist.
        Assert.Contains("__RegisterGameSystem", generatedText);
        Assert.Contains("RegisterGameSystem(", generatedText);
        Assert.Contains("\"MyGame.WaveSpawner\"", generatedText);
        Assert.Contains("new MyGame.WaveSpawner()", generatedText);

        // Should have partial class in correct namespace.
        Assert.Contains("namespace MyGame", generatedText);
        Assert.Contains("partial class WaveSpawner", generatedText);

        // Default order is 0.
        Assert.Contains("0)", generatedText);

        // No errors from the generator.
        Assert.DoesNotContain(diagnostics,
            d => d.Severity == DiagnosticSeverity.Error && d.Id.StartsWith("GE"));

        // Generated code should compile without errors.
        var compilationErrors = outputCompilation.GetDiagnostics()
            .Where(d => d.Severity == DiagnosticSeverity.Error)
            .ToList();
        Assert.Empty(compilationErrors);
    }

    // ------------------------------------------------------------------
    // 18. GameSystem_CustomOrder
    // ------------------------------------------------------------------
    [Fact]
    public void GameSystem_CustomOrder()
    {
        const string source = """
            using GameEngine.Scripting;

            namespace MyGame
            {
                public partial class EarlySystem : GameSystem
                {
                    public override int Order => 5;
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        Assert.Single(generatedTrees);
        var text = generatedTrees[0].GetText().ToString();

        // Should pass 5 as the order argument.
        Assert.Contains("5)", text);
        Assert.Contains("RegisterGameSystem(", text);

        Assert.DoesNotContain(diagnostics,
            d => d.Severity == DiagnosticSeverity.Error && d.Id.StartsWith("GE"));
    }

    // ------------------------------------------------------------------
    // 19. GameSystem_NotPartial_ProducesWarning
    // ------------------------------------------------------------------
    [Fact]
    public void GameSystem_NotPartial_ProducesWarning()
    {
        const string source = """
            using GameEngine.Scripting;

            namespace MyGame
            {
                public class NotPartialSystem : GameSystem
                {
                    public override void OnUpdate(float deltaTime) { }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        // Warning, not error: the system still runs through reflection discovery, it just
        // carries no generated registration (and therefore no [After]/[Before] ordering).
        AssertDiagnostic(diagnostics, "GE0017", DiagnosticSeverity.Warning);
        Assert.Empty(generatedTrees);
    }

    // ------------------------------------------------------------------
    // 20. GameSystem does not interfere with IEntitySystem generation
    // ------------------------------------------------------------------
    [Fact]
    public void GameSystem_DoesNotInterfereWithEntitySystem()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent { public float Value; }

                public partial struct HealthSystem : IEntitySystem
                {
                    public void Execute(ref Health health, float deltaTime) { }
                }

                public partial class MyGameSystem : GameSystem
                {
                    public override void OnUpdate(float deltaTime) { }
                }
            }
            """;

        var (outputCompilation, generatedTrees, diagnostics) = RunGenerator(source);

        // Should produce TWO generated files: one for IEntitySystem, one for GameSystem.
        Assert.Equal(2, generatedTrees.Length);

        var allText = string.Join("\n", generatedTrees.Select(t => t.GetText().ToString()));

        // Verify IEntitySystem generation.
        Assert.Contains("partial struct HealthSystem", allText);
        Assert.Contains("__RegisterSystem", allText);
        Assert.Contains("__Execute", allText);

        // Verify GameSystem generation.
        Assert.Contains("partial class MyGameSystem", allText);
        Assert.Contains("__RegisterGameSystem", allText);
        Assert.Contains("RegisterGameSystem(", allText);

        // No errors.
        Assert.DoesNotContain(diagnostics,
            d => d.Severity == DiagnosticSeverity.Error && d.Id.StartsWith("GE"));

        // Everything compiles.
        var compilationErrors = outputCompilation.GetDiagnostics()
            .Where(d => d.Severity == DiagnosticSeverity.Error)
            .ToList();
        Assert.Empty(compilationErrors);
    }

    [Fact]
    public void GameSystem_Nested_ProducesGE0019()
    {
        var source = StubSource + @"
class Outer
{
    public partial class InnerSystem : GameEngine.Scripting.GameSystem
    {
        public override void OnUpdate(float deltaTime) { }
    }
}
";
        var compilation = CreateCompilation(source);
        var generator = new EntitySystemGenerator();
        GeneratorDriver driver = CSharpGeneratorDriver.Create(generator);
        driver = driver.RunGeneratorsAndUpdateCompilation(
            compilation, out _, out var diagnostics);

        // Warning, not error: a nested subclass cannot receive a file-scope partial
        // registration, but reflection discovery still finds and runs it.
        Assert.Contains(diagnostics,
            d => d.Id == "GE0019" && d.Severity == DiagnosticSeverity.Warning);
    }

    // ==================================================================
    // Dependency attribute tests ([After] / [Before])
    // ==================================================================

    // ------------------------------------------------------------------
    // 22. DependencyAfter_PassesRunAfterToRegister
    // ------------------------------------------------------------------
    [Fact]
    public void DependencyAfter_PassesRunAfterToRegister()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent { public float Value; }

                public partial struct PhysicsSystem : IEntitySystem
                {
                    public void Execute(ref Health health, float deltaTime) { }
                }

                [After(typeof(PhysicsSystem))]
                public partial struct RenderSystem : IEntitySystem
                {
                    public void Execute(ref Health health, float deltaTime) { }
                }
            }
            """;

        var (outputCompilation, generatedTrees, diagnostics) = RunGenerator(source);

        // Should produce two generated files.
        Assert.Equal(2, generatedTrees.Length);

        var allText = string.Join("\n", generatedTrees.Select(t => t.GetText().ToString()));

        // RenderSystem should have runAfter referencing PhysicsSystem.
        Assert.Contains("runAfter: new[] { \"TestGame.PhysicsSystem\" }", allText);

        // No errors from the generator.
        Assert.DoesNotContain(diagnostics,
            d => d.Severity == DiagnosticSeverity.Error && d.Id.StartsWith("GE"));

        // Generated code should compile.
        var compilationErrors = outputCompilation.GetDiagnostics()
            .Where(d => d.Severity == DiagnosticSeverity.Error)
            .ToList();
        Assert.Empty(compilationErrors);
    }

    // ------------------------------------------------------------------
    // 23. DependencyBefore_PassesRunBeforeToRegister
    // ------------------------------------------------------------------
    [Fact]
    public void DependencyBefore_PassesRunBeforeToRegister()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent { public float Value; }

                public partial struct RenderSystem : IEntitySystem
                {
                    public void Execute(ref Health health, float deltaTime) { }
                }

                [Before(typeof(RenderSystem))]
                public partial struct PhysicsSystem : IEntitySystem
                {
                    public void Execute(ref Health health, float deltaTime) { }
                }
            }
            """;

        var (outputCompilation, generatedTrees, diagnostics) = RunGenerator(source);

        Assert.Equal(2, generatedTrees.Length);

        var allText = string.Join("\n", generatedTrees.Select(t => t.GetText().ToString()));

        // PhysicsSystem should have runBefore referencing RenderSystem.
        Assert.Contains("runBefore: new[] { \"TestGame.RenderSystem\" }", allText);

        Assert.DoesNotContain(diagnostics,
            d => d.Severity == DiagnosticSeverity.Error && d.Id.StartsWith("GE"));

        var compilationErrors = outputCompilation.GetDiagnostics()
            .Where(d => d.Severity == DiagnosticSeverity.Error)
            .ToList();
        Assert.Empty(compilationErrors);
    }

    // ------------------------------------------------------------------
    // 24. DependencyMultiple_PassesBothArrays
    // ------------------------------------------------------------------
    [Fact]
    public void DependencyMultiple_PassesBothArrays()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent { public float Value; }

                public partial struct PhysicsSystem : IEntitySystem
                {
                    public void Execute(ref Health health, float deltaTime) { }
                }

                public partial struct RenderSystem : IEntitySystem
                {
                    public void Execute(ref Health health, float deltaTime) { }
                }

                [After(typeof(PhysicsSystem))]
                [Before(typeof(RenderSystem))]
                public partial struct AnimationSystem : IEntitySystem
                {
                    public void Execute(ref Health health, float deltaTime) { }
                }
            }
            """;

        var (outputCompilation, generatedTrees, diagnostics) = RunGenerator(source);

        Assert.Equal(3, generatedTrees.Length);

        var allText = string.Join("\n", generatedTrees.Select(t => t.GetText().ToString()));

        // AnimationSystem should have both runAfter and runBefore.
        Assert.Contains("runAfter: new[] { \"TestGame.PhysicsSystem\" }", allText);
        Assert.Contains("runBefore: new[] { \"TestGame.RenderSystem\" }", allText);

        Assert.DoesNotContain(diagnostics,
            d => d.Severity == DiagnosticSeverity.Error && d.Id.StartsWith("GE"));

        var compilationErrors = outputCompilation.GetDiagnostics()
            .Where(d => d.Severity == DiagnosticSeverity.Error)
            .ToList();
        Assert.Empty(compilationErrors);
    }

    // ------------------------------------------------------------------
    // 25. GameSystem_WithDependencies
    // ------------------------------------------------------------------
    [Fact]
    public void GameSystem_WithDependencies()
    {
        const string source = """
            using GameEngine.Scripting;

            namespace MyGame
            {
                public partial class PhysicsGameSystem : GameSystem
                {
                    public override void OnUpdate(float deltaTime) { }
                }

                [After(typeof(PhysicsGameSystem))]
                public partial class RenderGameSystem : GameSystem
                {
                    public override void OnUpdate(float deltaTime) { }
                }
            }
            """;

        var (outputCompilation, generatedTrees, diagnostics) = RunGenerator(source);

        Assert.Equal(2, generatedTrees.Length);

        var allText = string.Join("\n", generatedTrees.Select(t => t.GetText().ToString()));

        // RenderGameSystem should have runAfter in its RegisterGameSystem call.
        Assert.Contains("runAfter: new[] { \"MyGame.PhysicsGameSystem\" }", allText);
        Assert.Contains("RegisterGameSystem(", allText);

        Assert.DoesNotContain(diagnostics,
            d => d.Severity == DiagnosticSeverity.Error && d.Id.StartsWith("GE"));

        var compilationErrors = outputCompilation.GetDiagnostics()
            .Where(d => d.Severity == DiagnosticSeverity.Error)
            .ToList();
        Assert.Empty(compilationErrors);
    }

    // ==================================================================
    // Optional component (ReadOnlyOptional<T>) tests
    // ==================================================================

    // ------------------------------------------------------------------
    // OptionalComponent_GeneratesArchetypeCheck
    // ------------------------------------------------------------------
    [Fact]
    public void OptionalComponent_GeneratesArchetypeCheck()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent { public float Value; }

                [StructLayout(LayoutKind.Sequential)]
                public struct Armor : IComponent { public float Value; }

                public partial struct DamageSystem : IEntitySystem
                {
                    public void Execute(ref Health health, ReadOnlyOptional<Armor> armor, float deltaTime)
                    {
                    }
                }
            }
            """;

        var (outputCompilation, generatedTrees, diagnostics) = RunGenerator(source, stubsInOwnAssembly: true);

        Assert.Single(generatedTrees);
        var text = generatedTrees[0].GetText().ToString();

        // Should call ArchetypeHasComponent for the optional component.
        Assert.Contains("ArchetypeHasComponent(__queryHandle, __a, __typeId_TestGame_Armor)", text);

        // Should have conditional span fetch.
        Assert.Contains("GetChunkReadOnlySpan<TestGame.Armor>", text);

        // Should construct ReadOnlyOptional per entity.
        Assert.Contains("new ReadOnlyOptional<TestGame.Armor>", text);
        Assert.Contains("ReadOnlyOptional<TestGame.Armor>.None", text);

        // Should pass __opt_ variable to Execute.
        Assert.Contains("__opt_TestGame_Armor", text);

        // Required component should still use GetChunkSpan (mutable).
        Assert.Contains("GetChunkSpan<TestGame.Health>", text);

        // No errors from the generator.
        Assert.DoesNotContain(diagnostics,
            d => d.Severity == DiagnosticSeverity.Error && d.Id.StartsWith("GE"));

        // Generated code should compile.
        var compilationErrors = outputCompilation.GetDiagnostics()
            .Where(d => d.Severity == DiagnosticSeverity.Error)
            .ToList();
        Assert.Empty(compilationErrors);
    }

    // ------------------------------------------------------------------
    // OptionalComponent_NotInRequiredQuery
    // ------------------------------------------------------------------
    [Fact]
    public void OptionalComponent_NotInRequiredQuery()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent { public float Value; }

                [StructLayout(LayoutKind.Sequential)]
                public struct Armor : IComponent { public float Value; }

                public partial struct DamageSystem : IEntitySystem
                {
                    public void Execute(ref Health health, ReadOnlyOptional<Armor> armor, float deltaTime)
                    {
                    }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        Assert.Single(generatedTrees);
        var text = generatedTrees[0].GetText().ToString();

        // The __req stackalloc should only contain the required type ID (Health),
        // NOT the optional type ID (Armor).
        // Find the __req line and verify it only has Health.
        var lines = text.Split('\n');
        var reqLine = lines.FirstOrDefault(l => l.Contains("stackalloc ulong[]"));
        Assert.NotNull(reqLine);
        Assert.Contains("__typeId_TestGame_Health", reqLine);
        Assert.DoesNotContain("__typeId_TestGame_Armor", reqLine);

        Assert.DoesNotContain(diagnostics,
            d => d.Severity == DiagnosticSeverity.Error && d.Id.StartsWith("GE"));
    }

    // ------------------------------------------------------------------
    // OptionalComponent_DiagnosticGE0021_DuplicateRequired
    // ------------------------------------------------------------------
    [Fact]
    public void OptionalComponent_DiagnosticGE0021_DuplicateRequired()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent { public float Value; }

                public partial struct BadSystem : IEntitySystem
                {
                    public void Execute(ref Health health, ReadOnlyOptional<Health> optHealth, float deltaTime) { }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        AssertDiagnostic(diagnostics, "GE0021", DiagnosticSeverity.Error);
        Assert.Empty(generatedTrees);
    }

    // ------------------------------------------------------------------
    // OptionalComponent_DiagnosticGE0022_PassedByRef
    // ------------------------------------------------------------------
    [Fact]
    public void OptionalComponent_DiagnosticGE0022_PassedByRef()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent { public float Value; }

                [StructLayout(LayoutKind.Sequential)]
                public struct Armor : IComponent { public float Value; }

                public partial struct BadSystem : IEntitySystem
                {
                    public void Execute(ref Health health, ref ReadOnlyOptional<Armor> armor, float deltaTime) { }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        AssertDiagnostic(diagnostics, "GE0022", DiagnosticSeverity.Error);
        Assert.Empty(generatedTrees);
    }

    // ------------------------------------------------------------------
    // OptionalComponent_RequiresAtLeastOneRequiredParam
    // ------------------------------------------------------------------
    [Fact]
    public void OptionalComponent_RequiresAtLeastOneRequiredParam()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Armor : IComponent { public float Value; }

                public partial struct OptionalOnlySystem : IEntitySystem
                {
                    public void Execute(ReadOnlyOptional<Armor> armor, float deltaTime) { }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        AssertDiagnostic(diagnostics, "GE0006", DiagnosticSeverity.Error);
        Assert.Empty(generatedTrees);
    }

    // ==================================================================
    // EntityCommands tests
    // ==================================================================

    // ------------------------------------------------------------------
    // EntityCommands_GeneratesCommandsInjection
    // ------------------------------------------------------------------
    [Fact]
    public void EntityCommands_GeneratesCommandsInjection()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent { public float Value; }

                public partial struct SpawnSystem : IEntitySystem
                {
                    public void Execute(ref Health health, EntityCommands commands, float deltaTime)
                    {
                    }
                }
            }
            """;

        var (outputCompilation, generatedTrees, diagnostics) = RunGenerator(source, stubsInOwnAssembly: true);

        Assert.Single(generatedTrees);
        var text = generatedTrees[0].GetText().ToString();

        // Should create __commands variable.
        Assert.Contains("var __commands = new GameEngine.Scripting.EntityCommands(worldHandle);", text);

        // Should pass __commands to Execute.
        Assert.Contains("__commands", text);

        // Should still have normal component handling.
        Assert.Contains("GetChunkSpan<TestGame.Health>", text);

        // No errors from the generator.
        Assert.DoesNotContain(diagnostics,
            d => d.Severity == DiagnosticSeverity.Error && d.Id.StartsWith("GE"));

        // Generated code should compile.
        var compilationErrors = outputCompilation.GetDiagnostics()
            .Where(d => d.Severity == DiagnosticSeverity.Error)
            .ToList();
        Assert.Empty(compilationErrors);
    }

    // ------------------------------------------------------------------
    // EntityCommands_DiagnosticGE0023_PassedByRef
    // ------------------------------------------------------------------
    [Fact]
    public void EntityCommands_DiagnosticGE0023_PassedByRef()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent { public float Value; }

                public partial struct BadSystem : IEntitySystem
                {
                    public void Execute(ref Health health, ref EntityCommands commands, float deltaTime) { }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        AssertDiagnostic(diagnostics, "GE0023", DiagnosticSeverity.Error);
        Assert.Empty(generatedTrees);
    }

    // ------------------------------------------------------------------
    // EntityCommands_DiagnosticGE0024_MultipleCommands
    // ------------------------------------------------------------------
    [Fact]
    public void EntityCommands_DiagnosticGE0024_MultipleCommands()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent { public float Value; }

                public partial struct BadSystem : IEntitySystem
                {
                    public void Execute(ref Health health, EntityCommands a, EntityCommands b, float deltaTime) { }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        AssertDiagnostic(diagnostics, "GE0024", DiagnosticSeverity.Error);
        Assert.Empty(generatedTrees);
    }

    // ------------------------------------------------------------------
    // EntityCommands_WithOtherParams — all param types together
    // ------------------------------------------------------------------
    [Fact]
    public void EntityCommands_WithOtherParams()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Position : IComponent { public float X, Y, Z; }

                [StructLayout(LayoutKind.Sequential)]
                public struct Velocity : IComponent { public float X, Y, Z; }

                public partial struct FullSystem : IEntitySystem
                {
                    public void Execute(ref Position pos, in Velocity vel, Entity entity,
                        EntityCommands commands, float deltaTime)
                    {
                    }
                }
            }
            """;

        var (outputCompilation, generatedTrees, diagnostics) = RunGenerator(source);

        Assert.Single(generatedTrees);
        var text = generatedTrees[0].GetText().ToString();

        // All param types present.
        Assert.Contains("GetChunkSpan<TestGame.Position>", text);
        Assert.Contains("GetChunkReadOnlySpan<TestGame.Velocity>", text);
        Assert.Contains("GetChunkEntities", text);
        Assert.Contains("var __commands = new GameEngine.Scripting.EntityCommands", text);
        Assert.Contains("deltaTime", text);

        // Execute call includes all params.
        Assert.Contains("ref __span_TestGame_Position[__i]", text);
        Assert.Contains("in __span_TestGame_Velocity[__i]", text);
        Assert.Contains("__entities[__i]", text);
        Assert.DoesNotContain("new global::GameEngine.Entity(", text);
        Assert.Contains("__commands", text);

        // No errors from the generator.
        Assert.DoesNotContain(diagnostics,
            d => d.Severity == DiagnosticSeverity.Error && d.Id.StartsWith("GE"));

        // Generated code should compile.
        var compilationErrors = outputCompilation.GetDiagnostics()
            .Where(d => d.Severity == DiagnosticSeverity.Error)
            .ToList();
        Assert.Empty(compilationErrors);
    }

    // ==================================================================
    // Priority 1: Untested Diagnostics
    // ==================================================================

    // ------------------------------------------------------------------
    // DiagnosticGE0003 — component type is not unmanaged (has string field)
    // ------------------------------------------------------------------
    [Fact]
    public void DiagnosticGE0003_NotUnmanaged()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct BadComponent : IComponent
                {
                    public string Name;
                }

                public partial struct BadSystem : IEntitySystem
                {
                    public void Execute(ref BadComponent comp, float deltaTime) { }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        AssertDiagnostic(diagnostics, "GE0003", DiagnosticSeverity.Error);
        Assert.Empty(generatedTrees);
    }

    // ------------------------------------------------------------------
    // DiagnosticGE0004 — parameter type does not implement IComponent
    // ------------------------------------------------------------------
    [Fact]
    public void DiagnosticGE0004_NotIComponent()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct PlainStruct
                {
                    public float Value;
                }

                public partial struct BadSystem : IEntitySystem
                {
                    public void Execute(ref PlainStruct data, float deltaTime) { }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        AssertDiagnostic(diagnostics, "GE0004", DiagnosticSeverity.Error);
        Assert.Empty(generatedTrees);
    }

    // ------------------------------------------------------------------
    // DiagnosticGE0004 — a uint entity id is not an injected parameter; the message names Entity
    // ------------------------------------------------------------------
    [Fact]
    public void DiagnosticGE0004_UintEntityIdNamesEntity()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent { public float Value; }

                public partial struct OldEntityIdSystem : IEntitySystem
                {
                    public void Execute(ref Health health, uint entityId) { }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        var diagnostic = Assert.Single(diagnostics, d => d.Id == "GE0004");
        Assert.Contains("an Entity to get the current entity", diagnostic.GetMessage());
        Assert.Empty(generatedTrees);
    }

    // ------------------------------------------------------------------
    // DiagnosticGE0005 — component missing [StructLayout]
    // ------------------------------------------------------------------
    [Fact]
    public void DiagnosticGE0005_MissingStructLayout()
    {
        const string source = """
            using GameEngine.Scripting;

            namespace TestGame
            {
                public struct Health : IComponent
                {
                    public float Value;
                }

                public partial struct BadSystem : IEntitySystem
                {
                    public void Execute(ref Health health, float deltaTime) { }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        AssertDiagnostic(diagnostics, "GE0005", DiagnosticSeverity.Error);
        Assert.Empty(generatedTrees);
    }

    // ------------------------------------------------------------------
    // DiagnosticGE0007 — no deltaTime parameter (warning, code still generated)
    // ------------------------------------------------------------------
    [Fact]
    public void DiagnosticGE0007_NoDeltaTime()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent { public float Value; }

                public partial struct NoDeltaSystem : IEntitySystem
                {
                    public void Execute(ref Health health) { }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        // GE0007 fires as a warning.
        AssertDiagnostic(diagnostics, "GE0007", DiagnosticSeverity.Warning);

        // It is only a warning, so generated code should still be produced.
        Assert.Single(generatedTrees);
        var text = generatedTrees[0].GetText().ToString();
        Assert.Contains("__RegisterSystem", text);
        Assert.Contains("__Execute", text);

        // No errors from the generator.
        Assert.DoesNotContain(diagnostics,
            d => d.Severity == DiagnosticSeverity.Error && d.Id.StartsWith("GE"));
    }

    // ------------------------------------------------------------------
    // DiagnosticGE0009 — generic Execute method
    // ------------------------------------------------------------------
    [Fact]
    public void DiagnosticGE0009_GenericExecute()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent { public float Value; }

                public partial struct GenericSystem : IEntitySystem
                {
                    public void Execute<T>(ref Health health, float deltaTime) { }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        AssertDiagnostic(diagnostics, "GE0009", DiagnosticSeverity.Error);
        Assert.Empty(generatedTrees);
    }

    // ------------------------------------------------------------------
    // DiagnosticGE0011 — async Execute method
    // ------------------------------------------------------------------
    [Fact]
    public void DiagnosticGE0011_AsyncExecute()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent { public float Value; }

                public partial struct AsyncSystem : IEntitySystem
                {
                    public async void Execute(ref Health health, float deltaTime) { }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        AssertDiagnostic(diagnostics, "GE0011", DiagnosticSeverity.Error);
        Assert.Empty(generatedTrees);
    }

    // ------------------------------------------------------------------
    // DiagnosticGE0015 — duplicate component type in Execute parameters
    // ------------------------------------------------------------------
    [Fact]
    public void DiagnosticGE0015_DuplicateComponent()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent { public float Value; }

                public partial struct DuplicateSystem : IEntitySystem
                {
                    public void Execute(ref Health a, ref Health b, float deltaTime) { }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        AssertDiagnostic(diagnostics, "GE0015", DiagnosticSeverity.Error);
        Assert.Empty(generatedTrees);
    }

    // ------------------------------------------------------------------
    // DiagnosticGE0018 — GameSystem without public parameterless constructor
    // ------------------------------------------------------------------
    [Fact]
    public void DiagnosticGE0018_NoParameterlessConstructor()
    {
        const string source = """
            using GameEngine.Scripting;

            namespace TestGame
            {
                public partial class BadGameSystem : GameSystem
                {
                    public BadGameSystem(int x) { }
                    public override void OnUpdate(float deltaTime) { }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        AssertDiagnostic(diagnostics, "GE0018", DiagnosticSeverity.Error);
        Assert.Empty(generatedTrees);
    }

    // ------------------------------------------------------------------
    // DiagnosticGE0020 — ReadOnlyOptional inner type does not implement IComponent
    // ------------------------------------------------------------------
    [Fact]
    public void DiagnosticGE0020_OptionalNotIComponent()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent { public float Value; }

                [StructLayout(LayoutKind.Sequential)]
                public struct PlainStruct
                {
                    public float Value;
                }

                public partial struct BadSystem : IEntitySystem
                {
                    public void Execute(ref Health health, ReadOnlyOptional<PlainStruct> opt, float deltaTime) { }
                }
            }
            """;

        var (_, generatedTrees, diagnostics) = RunGenerator(source);

        AssertDiagnostic(diagnostics, "GE0020", DiagnosticSeverity.Error);
        Assert.Empty(generatedTrees);
    }

    // ==================================================================
    // Priority 2: Critical Combinatorial Tests
    // ==================================================================

    // ------------------------------------------------------------------
    // AllParamTypesCombined — kitchen-sink test with all parameter kinds
    // ------------------------------------------------------------------
    [Fact]
    public void AllParamTypesCombined_GeneratesAndCompiles()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Position : IComponent { public float X, Y, Z; }

                [StructLayout(LayoutKind.Sequential)]
                public struct Velocity : IComponent { public float X, Y, Z; }

                [StructLayout(LayoutKind.Sequential)]
                public struct Armor : IComponent { public float Reduction; }

                [StructLayout(LayoutKind.Sequential)]
                public struct Static : IComponent { public byte Flag; }

                public partial struct OtherSystem : IEntitySystem
                {
                    void Execute(ref Position pos, float deltaTime) { }
                }

                [Without(typeof(Static))]
                [After(typeof(OtherSystem))]
                public partial struct KitchenSinkSystem : IEntitySystem
                {
                    public int Order => 5;

                    void Execute(ref Position pos, in Velocity vel, ReadOnlyOptional<Armor> armor,
                                 Entity entity, EntityCommands commands, float deltaTime)
                    {
                        pos.X += vel.X * deltaTime;
                    }
                }
            }
            """;

        var (outputCompilation, generatedTrees, diagnostics) = RunGenerator(source);

        // Should produce two generated files (OtherSystem + KitchenSinkSystem).
        Assert.Equal(2, generatedTrees.Length);

        var allText = string.Join("\n", generatedTrees.Select(t => t.GetText().ToString()));

        // Required component type IDs.
        Assert.Contains("__typeId_TestGame_Position", allText);
        Assert.Contains("__typeId_TestGame_Velocity", allText);

        // Optional component type ID (registered but NOT in __req).
        Assert.Contains("__typeId_TestGame_Armor", allText);

        // Excluded component type ID.
        Assert.Contains("__typeId_Excluded_TestGame_Static", allText);

        // ArchetypeHasComponent for optional Armor.
        Assert.Contains("ArchetypeHasComponent", allText);

        // GetChunkEntities for the Entity parameter.
        Assert.Contains("GetChunkEntities", allText);

        // EntityCommands injection.
        Assert.Contains("var __commands = new GameEngine.Scripting.EntityCommands", allText);

        // [After] dependency.
        Assert.Contains("runAfter: new[]", allText);

        // Order = 5 passed to RegisterEntitySystem.
        // Find the KitchenSinkSystem registration and verify order 5.
        var kitchenSinkTree = generatedTrees
            .FirstOrDefault(t => t.GetText().ToString().Contains("KitchenSinkSystem"));
        Assert.NotNull(kitchenSinkTree);
        var kitchenText = kitchenSinkTree!.GetText().ToString();
        Assert.Contains("5,", kitchenText);

        // Verify optional Armor is NOT in __req stackalloc.
        var lines = kitchenText.Split('\n');
        var reqLine = lines.FirstOrDefault(l => l.Contains("stackalloc ulong[]"));
        Assert.NotNull(reqLine);
        Assert.DoesNotContain("__typeId_TestGame_Armor", reqLine);

        // No errors from the generator.
        Assert.DoesNotContain(diagnostics,
            d => d.Severity == DiagnosticSeverity.Error && d.Id.StartsWith("GE"));

        // The output compilation should have zero errors.
        var compilationErrors = outputCompilation.GetDiagnostics()
            .Where(d => d.Severity == DiagnosticSeverity.Error)
            .ToList();
        Assert.Empty(compilationErrors);
    }

    // ------------------------------------------------------------------
    // MultipleOptionalComponents — two optionals generate two checks
    // ------------------------------------------------------------------
    [Fact]
    public void MultipleOptionalComponents_GeneratesMultipleChecks()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent { public float Value; }

                [StructLayout(LayoutKind.Sequential)]
                public struct Armor : IComponent { public float Reduction; }

                [StructLayout(LayoutKind.Sequential)]
                public struct Shield : IComponent { public float Capacity; }

                public partial struct MultiOptSystem : IEntitySystem
                {
                    public void Execute(ref Health health, ReadOnlyOptional<Armor> armor,
                                        ReadOnlyOptional<Shield> shield, float deltaTime) { }
                }
            }
            """;

        var (outputCompilation, generatedTrees, diagnostics) = RunGenerator(source);

        Assert.Single(generatedTrees);
        var text = generatedTrees[0].GetText().ToString();

        // Two ArchetypeHasComponent calls, one per optional.
        Assert.Contains("ArchetypeHasComponent(__queryHandle, __a, __typeId_TestGame_Armor)", text);
        Assert.Contains("ArchetypeHasComponent(__queryHandle, __a, __typeId_TestGame_Shield)", text);

        // Both optional spans.
        Assert.Contains("GetChunkReadOnlySpan<TestGame.Armor>", text);
        Assert.Contains("GetChunkReadOnlySpan<TestGame.Shield>", text);

        // Both ReadOnlyOptional constructions.
        Assert.Contains("new ReadOnlyOptional<TestGame.Armor>", text);
        Assert.Contains("new ReadOnlyOptional<TestGame.Shield>", text);

        // No errors from the generator.
        Assert.DoesNotContain(diagnostics,
            d => d.Severity == DiagnosticSeverity.Error && d.Id.StartsWith("GE"));

        // Generated code should compile.
        var compilationErrors = outputCompilation.GetDiagnostics()
            .Where(d => d.Severity == DiagnosticSeverity.Error)
            .ToList();
        Assert.Empty(compilationErrors);
    }

    // ------------------------------------------------------------------
    // GameSystem_AbstractBase_ConcreteSubclass — abstract skipped, concrete generated
    // ------------------------------------------------------------------
    [Fact]
    public void GameSystem_AbstractBase_ConcreteSubclass()
    {
        const string source = """
            using GameEngine.Scripting;

            namespace TestGame
            {
                public abstract class BaseSystem : GameSystem
                {
                }

                public partial class ConcreteSystem : BaseSystem
                {
                    public override void OnUpdate(float deltaTime) { }
                }
            }
            """;

        var (outputCompilation, generatedTrees, diagnostics) = RunGenerator(source);

        // Only ConcreteSystem should have generated code (abstract is skipped).
        Assert.Single(generatedTrees);

        var text = generatedTrees[0].GetText().ToString();

        // ConcreteSystem gets registration.
        Assert.Contains("partial class ConcreteSystem", text);
        Assert.Contains("__RegisterGameSystem", text);
        Assert.Contains("RegisterGameSystem(", text);
        Assert.Contains("new TestGame.ConcreteSystem()", text);

        // BaseSystem should NOT appear in generated code.
        Assert.DoesNotContain("partial class BaseSystem", text);

        // No errors from the generator.
        Assert.DoesNotContain(diagnostics,
            d => d.Severity == DiagnosticSeverity.Error && d.Id.StartsWith("GE"));

        // Generated code should compile.
        var compilationErrors = outputCompilation.GetDiagnostics()
            .Where(d => d.Severity == DiagnosticSeverity.Error)
            .ToList();
        Assert.Empty(compilationErrors);
    }

    // ------------------------------------------------------------------
    // Built-in component tests (F.6)
    // ------------------------------------------------------------------

    [Fact]
    public void BuiltInComponent_UsesGetComponentTypeIdByName()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                [BuiltInComponent("GameEngine::components::Position")]
                public struct Position : IComponent { public float X, Y, Z; }

                [StructLayout(LayoutKind.Sequential)]
                [BuiltInComponent("GameEngine::components::Velocity")]
                public struct Velocity : IComponent { public float X, Y, Z; }

                public partial struct MoveSystem : IEntitySystem
                {
                    public void Execute(ref Position pos, in Velocity vel, float deltaTime)
                    {
                        pos.X += vel.X * deltaTime;
                    }
                }
            }
            """;

        var (outputCompilation, generatedTrees, diagnostics) = RunGenerator(source);

        Assert.Single(generatedTrees);
        var text = generatedTrees[0].GetText().ToString();

        // Should use GetComponentTypeIdByName for built-in components.
        Assert.Contains("Ecs.GetComponentTypeIdByName(\"GameEngine::components::Position\")", text);
        Assert.Contains("Ecs.GetComponentTypeIdByName(\"GameEngine::components::Velocity\")", text);

        // Should NOT use RegisterBlobComponent for these.
        Assert.DoesNotContain("Ecs.RegisterBlobComponent(", text);

        // Should use slice-based iteration.
        Assert.Contains("GetChunkSpan<TestGame.Position>", text);
        Assert.Contains("GetChunkReadOnlySpan<TestGame.Velocity>", text);
        Assert.Contains("for (int __c = 0; __c < __chunkCount; __c++)", text);

        // No errors.
        Assert.DoesNotContain(diagnostics,
            d => d.Severity == DiagnosticSeverity.Error && d.Id.StartsWith("GE"));

        // Generated code should compile.
        var compilationErrors = outputCompilation.GetDiagnostics()
            .Where(d => d.Severity == DiagnosticSeverity.Error)
            .ToList();
        Assert.Empty(compilationErrors);
    }

    // A component the engine owns is a readonly mirror: a ref of it would write the chunk the engine
    // writes, so it is an error with the fix "take it as in"; the same parameter as in is accepted.
    [Fact]
    public void DiagnosticGE0027_RefOfEngineOwnedComponent()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Explicit, Size = 4)]
                [BuiltInComponent("GameEngine::Components::Clock")]
                public readonly partial struct Clock : IComponent { [FieldOffset(0)] public readonly float Elapsed; }

                public partial struct WritesSystem : IEntitySystem
                {
                    public void Execute(ref Clock clock, float deltaTime) { }
                }

                public partial struct ReadsSystem : IEntitySystem
                {
                    public void Execute(in Clock clock, float deltaTime) { }
                }
            }
            """;

        var (_, _, diagnostics) = RunGenerator(source);

        var refused = Assert.Single(diagnostics, d => d.Id == "GE0027");
        Assert.Equal(DiagnosticSeverity.Error, refused.Severity);
        Assert.Contains("take it as 'in'", refused.GetMessage());
        Assert.Contains("'clock'", refused.GetMessage());
    }

    // A ref of a mirror whose fields the engine keeps in part (a hidden GPU handle) may set fields, but a
    // whole-value assignment would write the engine's bytes too: an error with the fix "set the fields you
    // change". A mirror with no such field (Transform) takes a whole value.
    [Fact]
    public void DiagnosticGE0028_WholeValueWriteOfEngineFields()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Explicit, Size = 16)]
                [BuiltInComponent("GameEngine::Components::Renderer")]
                public partial struct Renderer : IComponent
                {
                    [FieldOffset(0)] public uint MeshId;
                    [FieldOffset(8)] private ulong m_MeshGpuHandleId;
                }

                [StructLayout(LayoutKind.Explicit, Size = 4)]
                [BuiltInComponent("GameEngine::Components::Pose")]
                public partial struct Pose : IComponent { [FieldOffset(0)] public float Yaw; }

                public partial struct RestoreSystem : IEntitySystem
                {
                    public void Execute(ref Renderer renderer, ref Pose pose, float deltaTime)
                    {
                        Renderer saved = renderer;
                        renderer.MeshId = 3;
                        renderer = saved;
                        pose = default;
                    }
                }
            }
            """;

        var (_, _, diagnostics) = RunGenerator(source);

        var refused = Assert.Single(diagnostics, d => d.Id == "GE0028");
        Assert.Equal(DiagnosticSeverity.Error, refused.Severity);
        Assert.Contains("set the fields you change", refused.GetMessage());
        Assert.Contains("renderer = saved", refused.Location.SourceTree!.ToString()
            .Substring(refused.Location.SourceSpan.Start, refused.Location.SourceSpan.Length));
    }

    [Fact]
    public void MixedBuiltInAndUserComponents_BothRegistrationPaths()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                [BuiltInComponent("GameEngine::components::Position")]
                public struct Position : IComponent { public float X, Y, Z; }

                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent { public float Value; }

                public partial struct DamageSystem : IEntitySystem
                {
                    public void Execute(ref Health health, in Position pos, float deltaTime)
                    {
                        health.Value -= 1.0f;
                    }
                }
            }
            """;

        var (outputCompilation, generatedTrees, diagnostics) = RunGenerator(source);

        Assert.Single(generatedTrees);
        var text = generatedTrees[0].GetText().ToString();

        // Health is a user component → RegisterBlobComponent.
        Assert.Contains("Ecs.RegisterBlobComponent(", text);
        Assert.Contains("\"TestGame.Health\"", text);

        // Position is built-in → GetComponentTypeIdByName.
        Assert.Contains("Ecs.GetComponentTypeIdByName(\"GameEngine::components::Position\")", text);

        // Slice-based iteration for both.
        Assert.Contains("GetChunkSpan<TestGame.Health>", text);
        Assert.Contains("GetChunkReadOnlySpan<TestGame.Position>", text);

        // No errors.
        Assert.DoesNotContain(diagnostics,
            d => d.Severity == DiagnosticSeverity.Error && d.Id.StartsWith("GE"));

        var compilationErrors = outputCompilation.GetDiagnostics()
            .Where(d => d.Severity == DiagnosticSeverity.Error)
            .ToList();
        Assert.Empty(compilationErrors);
    }

    [Fact]
    public void BuiltInComponent_AsOptional_UsesGetComponentTypeIdByName()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent { public float Value; }

                [StructLayout(LayoutKind.Sequential)]
                [BuiltInComponent("GameEngine::components::Velocity")]
                public struct Velocity : IComponent { public float X, Y, Z; }

                public partial struct OptionalVelSystem : IEntitySystem
                {
                    public void Execute(ref Health health, ReadOnlyOptional<Velocity> vel, float deltaTime)
                    {
                        if (vel.HasValue) health.Value += vel.Value.X;
                    }
                }
            }
            """;

        var (outputCompilation, generatedTrees, diagnostics) = RunGenerator(source);

        Assert.Single(generatedTrees);
        var text = generatedTrees[0].GetText().ToString();

        // Velocity is built-in and optional → GetComponentTypeIdByName.
        Assert.Contains("Ecs.GetComponentTypeIdByName(\"GameEngine::components::Velocity\")", text);

        // Health is user → RegisterBlobComponent.
        Assert.Contains("Ecs.RegisterBlobComponent(", text);

        // No errors.
        Assert.DoesNotContain(diagnostics,
            d => d.Severity == DiagnosticSeverity.Error && d.Id.StartsWith("GE"));

        var compilationErrors = outputCompilation.GetDiagnostics()
            .Where(d => d.Severity == DiagnosticSeverity.Error)
            .ToList();
        Assert.Empty(compilationErrors);
    }

    [Fact]
    public void ChunkBasedIteration_GeneratesChunkLoopWithEmptySkip()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Health : IComponent { public float Value; }

                public partial struct SimpleSystem : IEntitySystem
                {
                    public void Execute(ref Health health, float deltaTime)
                    {
                        health.Value -= deltaTime;
                    }
                }
            }
            """;

        var (outputCompilation, generatedTrees, diagnostics) = RunGenerator(source);

        Assert.Single(generatedTrees);
        var text = generatedTrees[0].GetText().ToString();

        // Verify chunk-cursor iteration pattern.
        Assert.Contains("for (int __c = 0; __c < __chunkCount; __c++)", text);
        Assert.Contains("if (__count == 0) continue;", text);

        // The entity-offset slice walk (O(chunks^2) native lookups) must be gone.
        Assert.DoesNotContain("GetComponentSlice", text);
        Assert.DoesNotContain("while (__offset", text);

        Assert.DoesNotContain(diagnostics,
            d => d.Severity == DiagnosticSeverity.Error && d.Id.StartsWith("GE"));

        var compilationErrors = outputCompilation.GetDiagnostics()
            .Where(d => d.Severity == DiagnosticSeverity.Error)
            .ToList();
        Assert.Empty(compilationErrors);
    }

    // ==================================================================
    // Component schema pipeline (D1): the generator exports each IComponent
    // struct's field table into the per-assembly registration hub. The
    // battery below asserts every emitted offset/size against the CLR's real
    // managed layout (Unsafe.ByteOffset / Unsafe.SizeOf) on structs declared
    // identically in THIS assembly — the generator's build-time walk and the
    // runtime's layout must agree byte-for-byte or chunk reads corrupt.
    // ==================================================================

    // Ground-truth twins of the structs fed to the generator in SchemaBatterySource.
    private enum SchemaMode { Off = 0, On = 1 }

    [StructLayout(LayoutKind.Sequential)]
    private struct SchemaPlainFloats { public float A; public float B; }

    [StructLayout(LayoutKind.Sequential)]
    private struct SchemaMixedAlign { public byte A; public int B; public byte C; public double D; public float E; }

    [StructLayout(LayoutKind.Sequential)]
    private struct SchemaBoolPadding { public bool A; public float B; public bool C; public bool D; public int E; }

    [StructLayout(LayoutKind.Sequential)]
    private struct SchemaVectors { public Vector3 P; public float S; public Vector2 U; public Vector4 Q; public Quaternion R; }

    [StructLayout(LayoutKind.Sequential, Pack = 1)]
    private struct SchemaPackedOne { public byte A; public int B; public short C; public double D; }

    [StructLayout(LayoutKind.Sequential)]
    private struct SchemaWithEnum { public SchemaMode M; public byte B; public long L; }

    private const string SchemaBatterySource = """
        using System.Numerics;
        using System.Runtime.InteropServices;
        using GameEngine.Scripting;

        namespace TestGame
        {
            public enum SchemaMode { Off = 0, On = 1 }

            [StructLayout(LayoutKind.Sequential)]
            public struct SchemaPlainFloats : IComponent { public float A; public float B; }

            [StructLayout(LayoutKind.Sequential)]
            public struct SchemaMixedAlign : IComponent { public byte A; public int B; public byte C; public double D; public float E; }

            [StructLayout(LayoutKind.Sequential)]
            public struct SchemaBoolPadding : IComponent { public bool A; public float B; public bool C; public bool D; public int E; }

            [StructLayout(LayoutKind.Sequential)]
            public struct SchemaVectors : IComponent { public Vector3 P; public float S; public Vector2 U; public Vector4 Q; public Quaternion R; }

            [StructLayout(LayoutKind.Sequential, Pack = 1)]
            public struct SchemaPackedOne : IComponent { public byte A; public int B; public short C; public double D; }

            [StructLayout(LayoutKind.Sequential)]
            public struct SchemaWithEnum : IComponent { public SchemaMode M; public byte B; public long L; }
        }
        """;

    private static int RuntimeOffset<TStruct, TField>(ref TStruct probe, ref TField field)
        where TStruct : unmanaged
        where TField : unmanaged
    {
        return (int)Unsafe.ByteOffset(
            ref Unsafe.As<TStruct, byte>(ref probe),
            ref Unsafe.As<TField, byte>(ref field));
    }

    /// <summary>
    /// Extracts (name -> offset/size/type) from the hub's RegisterComponentSchema call
    /// for one component.
    /// </summary>
    private static Dictionary<string, (uint Offset, uint Size, ushort Type)> ParseHubFields(
        string hubText, string componentFullName)
    {
        int start = hubText.IndexOf($"RegisterComponentSchema(\"{componentFullName}\"", StringComparison.Ordinal);
        Assert.True(start >= 0, $"hub has no registration for {componentFullName}:\n{hubText}");
        int end = hubText.IndexOf("RegisterComponentSchema(\"", start + 1, StringComparison.Ordinal);
        string block = end < 0 ? hubText.Substring(start) : hubText.Substring(start, end - start);

        var fields = new Dictionary<string, (uint, uint, ushort)>();
        foreach (Match m in Regex.Matches(block,
            @"new GameEngine\.ECS\.ComponentFieldDesc\(""(\w+)"", (\d+), (\d+), \(GameEngine\.ECS\.ComponentFieldType\)(\d+)\)"))
        {
            fields[m.Groups[1].Value] =
                (uint.Parse(m.Groups[2].Value), uint.Parse(m.Groups[3].Value), ushort.Parse(m.Groups[4].Value));
        }
        return fields;
    }

    private static void AssertHubField(
        Dictionary<string, (uint Offset, uint Size, ushort Type)> fields,
        string name, int runtimeOffset, uint size, ushort type)
    {
        Assert.True(fields.ContainsKey(name), $"schema is missing field '{name}'");
        var f = fields[name];
        Assert.Equal((uint)runtimeOffset, f.Offset);
        Assert.Equal(size, f.Size);
        Assert.Equal(type, f.Type);
    }

    [Fact]
    public void ComponentSchema_Offsets_MatchRuntimeManagedLayout()
    {
        var (outputCompilation, hubText, diagnostics) = RunGeneratorSchemaHub(SchemaBatterySource);
        Assert.False(string.IsNullOrEmpty(hubText), "schema hub was not emitted");
        Assert.DoesNotContain(diagnostics, d => d.Severity == DiagnosticSeverity.Error);

        // ComponentFieldType values (mirror of the native FieldTypeId taxonomy).
        const ushort kBool = 1, kUInt8 = 6, kInt16 = 3, kInt32 = 4, kInt64 = 5;
        const ushort kFloat = 10, kDouble = 11, kVec2 = 12, kVec3 = 13, kVec4 = 14, kQuat = 15;

        {
            var p = default(SchemaPlainFloats);
            var f = ParseHubFields(hubText, "TestGame.SchemaPlainFloats");
            Assert.Equal(2, f.Count);
            AssertHubField(f, "A", RuntimeOffset(ref p, ref p.A), 4, kFloat);
            AssertHubField(f, "B", RuntimeOffset(ref p, ref p.B), 4, kFloat);
            Assert.Contains($"{Unsafe.SizeOf<SchemaPlainFloats>()} == Unsafe.SizeOf<global::TestGame.SchemaPlainFloats>()", hubText);
        }
        {
            var p = default(SchemaMixedAlign);
            var f = ParseHubFields(hubText, "TestGame.SchemaMixedAlign");
            Assert.Equal(5, f.Count);
            AssertHubField(f, "A", RuntimeOffset(ref p, ref p.A), 1, kUInt8);
            AssertHubField(f, "B", RuntimeOffset(ref p, ref p.B), 4, kInt32);
            AssertHubField(f, "C", RuntimeOffset(ref p, ref p.C), 1, kUInt8);
            AssertHubField(f, "D", RuntimeOffset(ref p, ref p.D), 8, kDouble);
            AssertHubField(f, "E", RuntimeOffset(ref p, ref p.E), 4, kFloat);
            Assert.Contains($"{Unsafe.SizeOf<SchemaMixedAlign>()} == Unsafe.SizeOf<global::TestGame.SchemaMixedAlign>()", hubText);
        }
        {
            // bool is ONE byte in managed layout (Marshal.OffsetOf would report 4) — the
            // schema must describe the managed layout, because that's what chunk spans hold.
            var p = default(SchemaBoolPadding);
            var f = ParseHubFields(hubText, "TestGame.SchemaBoolPadding");
            Assert.Equal(5, f.Count);
            AssertHubField(f, "A", RuntimeOffset(ref p, ref p.A), 1, kBool);
            AssertHubField(f, "B", RuntimeOffset(ref p, ref p.B), 4, kFloat);
            AssertHubField(f, "C", RuntimeOffset(ref p, ref p.C), 1, kBool);
            AssertHubField(f, "D", RuntimeOffset(ref p, ref p.D), 1, kBool);
            AssertHubField(f, "E", RuntimeOffset(ref p, ref p.E), 4, kInt32);
            Assert.Contains($"{Unsafe.SizeOf<SchemaBoolPadding>()} == Unsafe.SizeOf<global::TestGame.SchemaBoolPadding>()", hubText);
        }
        {
            var p = default(SchemaVectors);
            var f = ParseHubFields(hubText, "TestGame.SchemaVectors");
            Assert.Equal(5, f.Count);
            AssertHubField(f, "P", RuntimeOffset(ref p, ref p.P), 12, kVec3);
            AssertHubField(f, "S", RuntimeOffset(ref p, ref p.S), 4, kFloat);
            AssertHubField(f, "U", RuntimeOffset(ref p, ref p.U), 8, kVec2);
            AssertHubField(f, "Q", RuntimeOffset(ref p, ref p.Q), 16, kVec4);
            AssertHubField(f, "R", RuntimeOffset(ref p, ref p.R), 16, kQuat);
            Assert.Contains($"{Unsafe.SizeOf<SchemaVectors>()} == Unsafe.SizeOf<global::TestGame.SchemaVectors>()", hubText);
        }
        {
            var p = default(SchemaPackedOne);
            var f = ParseHubFields(hubText, "TestGame.SchemaPackedOne");
            Assert.Equal(4, f.Count);
            AssertHubField(f, "A", RuntimeOffset(ref p, ref p.A), 1, kUInt8);
            AssertHubField(f, "B", RuntimeOffset(ref p, ref p.B), 4, kInt32);
            AssertHubField(f, "C", RuntimeOffset(ref p, ref p.C), 2, kInt16);
            AssertHubField(f, "D", RuntimeOffset(ref p, ref p.D), 8, kDouble);
            Assert.Contains($"{Unsafe.SizeOf<SchemaPackedOne>()} == Unsafe.SizeOf<global::TestGame.SchemaPackedOne>()", hubText);
        }
        {
            var p = default(SchemaWithEnum);
            var f = ParseHubFields(hubText, "TestGame.SchemaWithEnum");
            Assert.Equal(3, f.Count);
            AssertHubField(f, "M", RuntimeOffset(ref p, ref p.M), 4, kInt32); // enum -> underlying int
            AssertHubField(f, "B", RuntimeOffset(ref p, ref p.B), 1, kUInt8);
            AssertHubField(f, "L", RuntimeOffset(ref p, ref p.L), 8, kInt64);
            Assert.Contains($"{Unsafe.SizeOf<SchemaWithEnum>()} == Unsafe.SizeOf<global::TestGame.SchemaWithEnum>()", hubText);
        }

        // The hub (including nothing outside #if DEBUG here) must compile.
        Assert.Empty(outputCompilation.GetDiagnostics()
            .Where(d => d.Severity == DiagnosticSeverity.Error));
    }

    [Fact]
    public void ComponentSchema_DebugOffsetAsserts_Compile()
    {
        // Re-run the generator with DEBUG defined so the emitted
        // __ValidateSchemaOffsets block (Unsafe.ByteOffset asserts) is compiled.
        var parseOptions = new CSharpParseOptions(preprocessorSymbols: new[] { "DEBUG" });
        var compilation = CreateCompilation(SchemaBatterySource);
        GeneratorDriver driver = CSharpGeneratorDriver.Create(
            new ISourceGenerator[] { new EntitySystemGenerator().AsSourceGenerator() },
            parseOptions: parseOptions);
        driver.RunGeneratorsAndUpdateCompilation(compilation, out var outputCompilation, out _);

        var hub = outputCompilation.SyntaxTrees.FirstOrDefault(
            t => t.FilePath.EndsWith("__ComponentSchemas.g.cs", StringComparison.Ordinal));
        Assert.NotNull(hub);
        Assert.Contains("__ValidateSchemaOffsets", hub!.GetText().ToString());
        Assert.Empty(outputCompilation.GetDiagnostics()
            .Where(d => d.Severity == DiagnosticSeverity.Error));
    }

    [Fact]
    public void ComponentSchema_UnsupportedField_SkippedWithGE0025_OffsetsStillCorrect()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                public struct Inner { public float X; public float Y; }

                [StructLayout(LayoutKind.Sequential)]
                public struct Holder : IComponent
                {
                    public float Before;
                    public Inner Nested;   // unknown composite: skipped, still occupies space
                    public float After;
                }
            }
            """;

        var (_, hubText, diagnostics) = RunGeneratorSchemaHub(source);
        AssertDiagnostic(diagnostics, "GE0025", DiagnosticSeverity.Warning);

        var f = ParseHubFields(hubText, "TestGame.Holder");
        Assert.Equal(2, f.Count); // Nested is excluded
        Assert.False(f.ContainsKey("Nested"));
        Assert.Equal(0u, f["Before"].Offset);
        Assert.Equal(12u, f["After"].Offset); // the skipped 8-byte Inner still consumed layout
    }

    [Fact]
    public void ComponentSchema_RenderLayerMaskField_IsTheRenderLayerMaskFieldType()
    {
        // A render layer field registers as the native RenderLayerMask field type (22), one 4-byte word,
        // so the scene writes it as layer numbers; an unmapped struct would be skipped instead.
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace GameEngine.Scripting
            {
                [StructLayout(LayoutKind.Sequential)]
                public readonly struct RenderLayerMask { public readonly uint Bits; }
            }

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Layered : IComponent
                {
                    public float Before;
                    public RenderLayerMask Layers;
                }
            }
            """;

        var (_, hubText, diagnostics) = RunGeneratorSchemaHub(source);
        Assert.DoesNotContain(diagnostics, d => d.Severity == DiagnosticSeverity.Error);

        var f = ParseHubFields(hubText, "TestGame.Layered");
        Assert.Equal(2, f.Count);
        AssertHubField(f, "Layers", 4, 4, 22);
    }

    [Fact]
    public void ComponentSchema_WorldPositionField_IsTheWorldPositionFieldType()
    {
        // A world position field registers as the native WorldPosition field type (23), three doubles, so the scene
        // saves it exactly; an unmapped struct would be skipped instead.
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace GameEngine.Scripting
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct WorldPosition { public double X; public double Y; public double Z; }
            }

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Beacon : IComponent
                {
                    public float Before;
                    public WorldPosition Point;
                }
            }
            """;

        var (_, hubText, diagnostics) = RunGeneratorSchemaHub(source);
        Assert.DoesNotContain(diagnostics, d => d.Severity == DiagnosticSeverity.Error);

        var f = ParseHubFields(hubText, "TestGame.Beacon");
        Assert.Equal(2, f.Count);
        AssertHubField(f, "Point", 8, 24, 23);
    }

    [Fact]
    public void ComponentSchema_PrefabRefField_IsAnAssetGuidThatNamesThePrefabCategory()
    {
        // A PrefabRef field registers as an AssetGuid field (18) of the prefab category (AssetType::Prefab, 42), so
        // the scene saves it, the Inspector offers prefabs and a scene that holds it keeps the prefab loaded. The
        // stubs are a referenced assembly, as the engine is to a game, so the private fields of AssetGuid are not seen.
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Barracks : IComponent
                {
                    public float Before;
                    public PrefabRef Soldier;
                }
            }
            """;

        var (_, hubText, diagnostics) = RunGeneratorSchemaHub(source, stubsInOwnAssembly: true);
        Assert.DoesNotContain(diagnostics, d => d.Severity == DiagnosticSeverity.Error);
        Assert.Contains(
            "new GameEngine.ECS.ComponentFieldDesc(\"Soldier\", 4, 16, (GameEngine.ECS.ComponentFieldType)18, 42)",
            hubText);
    }

    [Fact]
    public void ComponentSchema_AutoLayout_GE0026_NotExported()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Auto)]
                public struct AutoComp : IComponent { public float A; }
            }
            """;

        var (_, hubText, diagnostics) = RunGeneratorSchemaHub(source);
        AssertDiagnostic(diagnostics, "GE0026", DiagnosticSeverity.Warning);
        Assert.DoesNotContain("AutoComp", hubText);
    }

    [Fact]
    public void ComponentSchema_BuiltInComponent_NotExported()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [BuiltInComponent("GameEngine::Components::Transform")]
                [StructLayout(LayoutKind.Sequential)]
                public struct TransformMirror : IComponent { public float M00; }
            }
            """;

        var (_, hubText, diagnostics) = RunGeneratorSchemaHub(source);
        Assert.DoesNotContain("TransformMirror", hubText);
        AssertNoDiagnostic(diagnostics, "GE0026");
    }

    [Fact]
    public void ComponentSchema_PrivateAndBackingFields_ExcludedButConsumeLayout()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [StructLayout(LayoutKind.Sequential)]
                public struct Mixed : IComponent
                {
                    public float Shown;
                    private float _hidden;
                    public float AlsoShown;
                }
            }
            """;

        var (_, hubText, diagnostics) = RunGeneratorSchemaHub(source);
        // Private fields are intentional hiding, not an unsupported type: no GE0025.
        AssertNoDiagnostic(diagnostics, "GE0025");

        var f = ParseHubFields(hubText, "TestGame.Mixed");
        Assert.Equal(2, f.Count);
        Assert.Equal(0u, f["Shown"].Offset);
        Assert.Equal(8u, f["AlsoShown"].Offset); // _hidden consumed 4 bytes at offset 4
    }

    // ------------------------------------------------------------------
    // AI names: [AiInput], [AiCondition] and [AiEvent] classes
    // ------------------------------------------------------------------

    /// <summary>
    /// Each attributed class gets a module initializer that registers its name, and an input or a condition a batch
    /// that calls its method once for each entity; the output compiles with no error.
    /// </summary>
    [Fact]
    public void AiNames_EachClassRegistersItsNameAtModuleLoad()
    {
        const string source = """
            using GameEngine;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [AiInput("Threat", Caption = "Threat level", Unit = "m")]
                public static class Threat
                {
                    public static float Read(Entity agent) => 1f;
                }

                [AiCondition("Sees enemy")]
                internal static class SeesEnemy
                {
                    public static bool Test(Entity agent) => true;
                }

                [AiEvent("Alarm")]
                public static class Alarm { }
            }
            """;

        var (output, trees, diagnostics) = RunGenerator(source, stubsInOwnAssembly: true);

        Assert.Empty(diagnostics);
        Assert.Empty(output.GetDiagnostics().Where(d => d.Severity == DiagnosticSeverity.Error));
        string generated = string.Join("\n", trees.Select(t => t.GetText().ToString()));
        Assert.Equal(3, Regex.Matches(generated, @"\[global::System\.Runtime\.CompilerServices\.ModuleInitializer\]").Count);
        Assert.Contains("AiScriptNames.RegisterInput(typeof(global::TestGame.Threat), \"Threat\", \"Threat level\", \"m\",",
            generated);
        Assert.Contains("values[index] = global::TestGame.Threat.Read(agents[index]);", generated);
        Assert.Contains("AiScriptNames.RegisterCondition(typeof(global::TestGame.SeesEnemy), \"Sees enemy\",", generated);
        Assert.Contains("holds[index] = global::TestGame.SeesEnemy.Test(agents[index]);", generated);
        Assert.Contains("AiScriptNames.RegisterEvent(typeof(global::TestGame.Alarm), \"Alarm\");", generated);
    }

    /// <summary>
    /// A class whose method is missing, a class that the generated code cannot reach and an empty name are errors that
    /// name the fix, and register nothing.
    /// </summary>
    [Fact]
    public void AiNames_ClassWithoutItsMethodOrReachOrNameIsAnError()
    {
        const string source = """
            using GameEngine;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [AiInput("Threat")]
                public static class NoRead
                {
                    public static int Read(Entity agent) => 1;
                }

                public static class Outer
                {
                    [AiCondition("Hidden")]
                    private static class Hidden
                    {
                        public static bool Test(Entity agent) => true;
                    }
                }

                [AiEvent("")]
                public static class Unnamed { }
            }
            """;

        var (_, trees, diagnostics) = RunGenerator(source, stubsInOwnAssembly: true);

        AssertDiagnostic(diagnostics, "GE0029", DiagnosticSeverity.Error);
        Assert.Contains("public static float Read(Entity agent)",
            diagnostics.First(d => d.Id == "GE0029").GetMessage());
        AssertDiagnostic(diagnostics, "GE0030", DiagnosticSeverity.Error);
        AssertDiagnostic(diagnostics, "GE0031", DiagnosticSeverity.Error);
        Assert.DoesNotContain(trees, t => t.GetText().ToString().Contains("AiScriptNames."));
    }

    /// <summary>
    /// A generic class, two classes that give one generated file name and two classes that give one name are errors
    /// that name the fix; the first class of a clash keeps its registration.
    /// </summary>
    [Fact]
    public void AiNames_GenericClassAndClashingClassesAreErrors()
    {
        const string source = """
            using GameEngine;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [AiInput("Generic")]
                public static class Generic<T>
                {
                    public static float Read(Entity agent) => 1f;
                }

                [AiInput("First")]
                public static class A_B
                {
                    public static float Read(Entity agent) => 1f;
                }

                public static class A
                {
                    [AiInput("Second")]
                    public static class B
                    {
                        public static float Read(Entity agent) => 1f;
                    }
                }

                [AiEvent("Alarm")]
                public static class Alarm { }

                [AiEvent("Alarm")]
                public static class AlarmAgain { }
            }
            """;

        var (_, trees, diagnostics) = RunGenerator(source, stubsInOwnAssembly: true);

        AssertDiagnostic(diagnostics, "GE0032", DiagnosticSeverity.Error);
        AssertDiagnostic(diagnostics, "GE0033", DiagnosticSeverity.Error);
        AssertDiagnostic(diagnostics, "GE0034", DiagnosticSeverity.Error);
        Assert.Contains("give each class a name of its own", diagnostics.First(d => d.Id == "GE0034").GetMessage());
        string generated = string.Join("\n", trees.Select(t => t.GetText().ToString()));
        Assert.Contains("RegisterInput(typeof(global::TestGame.A_B), \"First\"", generated);
        Assert.DoesNotContain("\"Second\"", generated);
        Assert.Single(Regex.Matches(generated, @"RegisterEvent\("));
    }

    // ------------------------------------------------------------------
    // AI tasks: [AiTask] classes
    // ------------------------------------------------------------------

    /// <summary>
    /// A class with [AiTask] gets a registration with the size of its memory struct and a batch for each method that it
    /// has; a class with no Enter, no Exit and no memory registers a size of 0 and null for the missing methods. The
    /// output compiles with no error.
    /// </summary>
    [Fact]
    public void AiTask_ClassRegistersItsMemoryAndABatchForEachMethod()
    {
        const string source = """
            using GameEngine;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [AiTask("Rest")]
                public static class Rest
                {
                    public struct Memory { public uint EndTick; public float Weight; }

                    public static void Enter(ref Memory memory, in AiTaskContext context) => memory.EndTick = context.Tick + 3;

                    public static AiTaskStatus Tick(ref Memory memory, in AiTaskContext context) =>
                        context.Tick >= memory.EndTick ? AiTaskStatus.Succeeded : AiTaskStatus.Running;

                    public static void Exit(ref Memory memory, in AiTaskContext context, AiTaskExitReason reason) { }
                }

                [AiTask("Idle")]
                internal static class Idle
                {
                    public static AiTaskStatus Tick(in AiTaskContext context) => AiTaskStatus.Running;
                }
            }
            """;

        var (output, trees, diagnostics) = RunGenerator(source, stubsInOwnAssembly: true);

        Assert.Empty(diagnostics);
        Assert.Empty(output.GetDiagnostics().Where(d => d.Severity == DiagnosticSeverity.Error));
        string generated = string.Join("\n", trees.Select(t => t.GetText().ToString())).Replace("\r\n", "\n");
        Assert.Contains("AiScriptNames.RegisterTask(typeof(global::TestGame.Rest), \"Rest\", " +
                        "global::System.Runtime.CompilerServices.Unsafe.SizeOf<global::TestGame.Rest.Memory>(),",
            generated);
        Assert.Contains("global::TestGame.Rest.Enter(ref calls.Memory<global::TestGame.Rest.Memory>(index), " +
                        "calls.Context(index));", generated);
        Assert.Contains("calls.SetResult(index, global::TestGame.Rest.Tick(ref calls.Memory<global::TestGame.Rest.Memory>" +
                        "(index), calls.Context(index)));", generated);
        Assert.Contains("global::TestGame.Rest.Exit(ref calls.Memory<global::TestGame.Rest.Memory>(index), " +
                        "calls.Context(index), calls.Reason(index));", generated);
        Assert.Contains("ReportTaskException(typeof(global::TestGame.Rest), \"Rest\", \"Tick\", exception);", generated);
        Assert.Contains("AiScriptNames.RegisterTask(typeof(global::TestGame.Idle), \"Idle\", 0,\n" +
                        "                global::System.Array.Empty<global::GameEngine.Scripting.AiArgumentType>(),\n" +
                        "                global::System.Array.Empty<global::GameEngine.Scripting.AiArgumentAttribute>(),\n" +
                        "                0,\n                null,", generated);
        Assert.Contains("calls.SetResult(index, global::TestGame.Idle.Tick(calls.Context(index)));", generated);
    }

    /// <summary>
    /// A task class with no Tick, with a method of the wrong shape, with methods that name two memory types, or with a
    /// memory struct that holds a reference, an Entity or more than 252 bytes is an error that names the fix, and
    /// registers nothing.
    /// </summary>
    [Fact]
    public void AiTask_WrongMethodsOrMemoryAreErrors()
    {
        const string source = """
            using GameEngine;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [AiTask("NoTick")]
                public static class NoTick
                {
                    public static void Enter(in AiTaskContext context) { }
                }

                [AiTask("WrongExit")]
                public static class WrongExit
                {
                    public static AiTaskStatus Tick(in AiTaskContext context) => AiTaskStatus.Running;
                    public static void Exit(in AiTaskContext context) { }
                }

                [AiTask("TwoMemories")]
                public static class TwoMemories
                {
                    public struct First { public int Value; }
                    public struct Second { public int Value; }
                    public static void Enter(ref First memory, in AiTaskContext context) { }
                    public static AiTaskStatus Tick(ref Second memory, in AiTaskContext context) => AiTaskStatus.Running;
                }

                [AiTask("Reference")]
                public static class Reference
                {
                    public struct Memory { public string Name; }
                    public static AiTaskStatus Tick(ref Memory memory, in AiTaskContext context) => AiTaskStatus.Running;
                }

                [AiTask("Pointer")]
                public static unsafe class Pointer
                {
                    public struct Memory { public uint Count; public int* Next; }
                    public static AiTaskStatus Tick(ref Memory memory, in AiTaskContext context) => AiTaskStatus.Running;
                }

                [AiTask("FunctionPointer")]
                public static unsafe class FunctionPointer
                {
                    public struct Inner { public delegate*<void> Callback; }
                    public struct Memory { public Inner Value; }
                    public static AiTaskStatus Tick(ref Memory memory, in AiTaskContext context) => AiTaskStatus.Running;
                }

                [AiTask("Holder")]
                public static class Holder
                {
                    public struct Memory { public uint Count; public Entity Target; }
                    public static AiTaskStatus Tick(ref Memory memory, in AiTaskContext context) => AiTaskStatus.Running;
                }

                [AiTask("Big")]
                public static unsafe class Big
                {
                    public struct Memory { public fixed uint Cells[64]; }
                    public static AiTaskStatus Tick(ref Memory memory, in AiTaskContext context) => AiTaskStatus.Running;
                }
            }
            """;

        var (_, trees, diagnostics) = RunGenerator(source, stubsInOwnAssembly: true);

        string[] missing = diagnostics.Where(d => d.Id == "GE0029").Select(d => d.GetMessage()).ToArray();
        Assert.Equal(2, missing.Length);
        Assert.Contains(missing, message =>
            message.Contains("public static AiTaskStatus Tick(ref TMemory memory, in AiTaskContext context)"));
        Assert.Contains(missing, message => message.Contains(
            "public static void Exit(ref TMemory memory, in AiTaskContext context, AiTaskExitReason reason)"));
        AssertDiagnostic(diagnostics, "GE0035", DiagnosticSeverity.Error);
        string twoMemories = diagnostics.First(d => d.Id == "GE0035").GetMessage();
        Assert.Contains("TestGame.TwoMemories.First", twoMemories);
        Assert.Contains("TestGame.TwoMemories.Second", twoMemories);
        string[] notValues = diagnostics.Where(d => d.Id == "GE0036").Select(d => d.GetMessage()).ToArray();
        Assert.Equal(3, notValues.Length);
        Assert.Contains(notValues, message => message.Contains("TestGame.Pointer.Memory"));
        Assert.Contains(notValues, message => message.Contains("TestGame.FunctionPointer.Memory"));
        AssertDiagnostic(diagnostics, "GE0037", DiagnosticSeverity.Error);
        AssertDiagnostic(diagnostics, "GE0038", DiagnosticSeverity.Error);
        Assert.Contains("takes 256 bytes", diagnostics.First(d => d.Id == "GE0038").GetMessage());
        Assert.DoesNotContain(trees, t => t.GetText().ToString().Contains("AiScriptNames."));
    }

    /// <summary>
    /// A memory struct with a number of the size of a pointer (nint, nuint, IntPtr or UIntPtr) is an error whichever
    /// assembly declares it: the rule reads the special type of the field, not the fields that the compile sees in it.
    /// </summary>
    [Theory]
    [InlineData("nint")]
    [InlineData("nuint")]
    [InlineData("System.IntPtr")]
    [InlineData("System.UIntPtr")]
    public void AiTask_PointerSizeNumberInTheMemoryIsAnErrorInEachAssembly(string field)
    {
        string memory = "public struct PointerMemory { public uint Count; public " + field + " Handle; }";
        string task = """
            using GameEngine;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [AiTask("Handle")]
                public static class HandleTask
                {
                    public static AiTaskStatus Tick(ref MEMORY memory, in AiTaskContext context) => AiTaskStatus.Running;
                }
            }
            """;
        string inSource = task.Replace("MEMORY", "PointerMemory") + "\nnamespace TestGame { " + memory + " }";

        var (_, _, sourceDiagnostics) = RunGenerator(inSource, stubsInOwnAssembly: true);
        var (_, _, libraryDiagnostics) = RunGenerator(task.Replace("MEMORY", "GameLibrary.PointerMemory"),
            stubsInOwnAssembly: true, librarySource: "namespace GameLibrary { " + memory + " }");

        Assert.Contains("PointerMemory", sourceDiagnostics.Single(d => d.Id == "GE0036").GetMessage());
        Assert.Contains("PointerMemory", libraryDiagnostics.Single(d => d.Id == "GE0036").GetMessage());
    }

    // ------------------------------------------------------------------
    // AI commands: [AiCommand] classes
    // ------------------------------------------------------------------

    /// <summary>
    /// A class with [AiCommand] registers its name, the type and the size of its data and one batch, whose loop tests the
    /// AI entity of each order before Apply; a class with no data registers null and 0. The output compiles with no
    /// error.
    /// </summary>
    [Fact]
    public void AiCommand_ClassRegistersItsDataAndABatchThatTestsTheAgent()
    {
        const string source = """
            using GameEngine;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [AiCommand("Strike")]
                public static class Strike
                {
                    public struct Data { public Entity Enemy; public float Damage; }

                    public static void Apply(Entity agent, in Data data) { }
                }

                [AiCommand("Wave")]
                internal static class Wave
                {
                    public static void Apply(Entity agent) { }
                }
            }
            """;

        var (output, trees, diagnostics) = RunGenerator(source, stubsInOwnAssembly: true);

        Assert.Empty(diagnostics);
        Assert.Empty(output.GetDiagnostics().Where(d => d.Severity == DiagnosticSeverity.Error));
        string generated = string.Join("\n", trees.Select(t => t.GetText().ToString())).Replace("\r\n", "\n");
        Assert.Contains("AiScriptNames.RegisterCommand(typeof(global::TestGame.Strike), \"Strike\", " +
                        "typeof(global::TestGame.Strike.Data), " +
                        "global::System.Runtime.CompilerServices.Unsafe.SizeOf<global::TestGame.Strike.Data>(),",
            generated);
        Assert.Contains("if (!calls.IsAgentAlive(index))\n                            continue;\n" +
                        "                        try\n                        {\n" +
                        "                            global::TestGame.Strike.Apply(calls.Agent(index), " +
                        "in calls.Data<global::TestGame.Strike.Data>(index));", generated);
        Assert.Contains("ReportCommandException(typeof(global::TestGame.Strike), \"Strike\", exception);", generated);
        Assert.Contains("AiScriptNames.RegisterCommand(typeof(global::TestGame.Wave), \"Wave\", null, 0,", generated);
        Assert.Contains("global::TestGame.Wave.Apply(calls.Agent(index));", generated);
    }

    /// <summary>
    /// A command class with no Apply, with an Apply of another shape, with data that is not a struct of values or that
    /// is over 64 bytes, and two classes with one command name are errors that name the fix.
    /// </summary>
    [Fact]
    public void AiCommand_WrongApplyOrDataOrNameAreErrors()
    {
        const string source = """
            using GameEngine;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [AiCommand("NoApply")]
                public static class NoApply
                {
                }

                [AiCommand("WrongApply")]
                public static class WrongApply
                {
                    public struct Data { public int Value; }
                    public static void Apply(Entity agent, ref Data data) { }
                }

                [AiCommand("Reference")]
                public static class Reference
                {
                    public struct Data { public string Name; }
                    public static void Apply(Entity agent, in Data data) { }
                }

                [AiCommand("Handle")]
                public static class Handle
                {
                    public struct Data { public nint Value; }
                    public static void Apply(Entity agent, in Data data) { }
                }

                [AiCommand("Big")]
                public static unsafe class Big
                {
                    public struct Data { public fixed uint Values[20]; }
                    public static void Apply(Entity agent, in Data data) { }
                }

                [AiCommand("Strike")]
                public static class StrikeCommand
                {
                    public static void Apply(Entity agent) { }
                }

                [AiCommand("Strike")]
                public static class HitCommand
                {
                    public static void Apply(Entity agent) { }
                }
            }
            """;

        var (_, trees, diagnostics) = RunGenerator(source, stubsInOwnAssembly: true);

        string[] missing = diagnostics.Where(d => d.Id == "GE0029").Select(d => d.GetMessage()).ToArray();
        Assert.Equal(2, missing.Length);
        Assert.All(missing, message =>
            Assert.Contains("has [AiCommand] but no 'public static void Apply(Entity agent, in TData data)'", message));
        string[] notValues = diagnostics.Where(d => d.Id == "GE0039").Select(d => d.GetMessage()).ToArray();
        Assert.Equal(2, notValues.Length);
        Assert.Contains(notValues, message => message.Contains("its data 'TestGame.Reference.Data' is not a struct of " +
                                                               "value fields"));
        Assert.Contains(notValues, message => message.Contains("TestGame.Handle.Data"));
        Assert.Contains("its data 'TestGame.Big.Data' is 80 bytes; an order holds 64 bytes at most",
            diagnostics.Single(d => d.Id == "GE0040").GetMessage());
        Assert.Contains("'TestGame.HitCommand' and 'TestGame.StrikeCommand' both have [AiCommand(\"Strike\")]",
            diagnostics.Single(d => d.Id == "GE0034").GetMessage());
        string generated = string.Join("\n", trees.Select(t => t.GetText().ToString()));
        Assert.Single(Regex.Matches(generated, @"RegisterCommand\("));
    }

    // ------------------------------------------------------------------
    // AI arguments: [AiArgument] fields of a condition or a task
    // ------------------------------------------------------------------

    /// <summary>
    /// A condition and a task with an arguments struct register its fields in their order, with the type, the caption,
    /// the unit and the default of each, and the size of the struct; the batch gives Test, and each task method that
    /// takes the struct, the struct of its call, and a method that leaves it out still runs. The output compiles with no
    /// error.
    /// </summary>
    [Fact]
    public void AiArgument_ClassRegistersItsArgumentsInTheOrderOfTheFields()
    {
        const string source = """
            using System.Numerics;
            using GameEngine;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [AiCondition("HealthBelow")]
                public static class HealthBelow
                {
                    public struct Arguments
                    {
                        [AiArgument("fraction", Caption = "Health fraction", Default = 0.5f)]
                        public float Fraction;
                    }

                    public static bool Test(Entity agent, in Arguments arguments) => arguments.Fraction > 0f;
                }

                [AiTask("GuardWait")]
                public static class GuardWait
                {
                    public struct Arguments
                    {
                        [AiArgument("ticks", Caption = "Wait time", Unit = "ticks", Default = 40u)]
                        public uint Ticks;

                        [AiArgument("post", Caption = "Post")]
                        public Entity Post;

                        [AiArgument("offset", Unit = "m", Default = new[] { 0f, 0f, 1.5f })]
                        public Vector3 Offset;
                    }

                    public struct Memory { public uint EndTick; }

                    public static void Enter(ref Memory memory, in AiTaskContext context, in Arguments arguments) =>
                        memory.EndTick = context.Tick + arguments.Ticks;

                    public static AiTaskStatus Tick(ref Memory memory, in AiTaskContext context) =>
                        context.Tick < memory.EndTick ? AiTaskStatus.Running : AiTaskStatus.Succeeded;

                    public static void Exit(ref Memory memory, in AiTaskContext context, AiTaskExitReason reason,
                        in Arguments arguments) { }
                }
            }
            """;

        var (output, trees, diagnostics) = RunGenerator(source, stubsInOwnAssembly: true);

        Assert.Empty(diagnostics);
        Assert.Empty(output.GetDiagnostics().Where(d => d.Severity == DiagnosticSeverity.Error));
        string generated = string.Join("\n", trees.Select(t => t.GetText().ToString())).Replace("\r\n", "\n");
        Assert.Contains("new global::GameEngine.Scripting.AiArgumentType[] { " +
                        "global::GameEngine.Scripting.AiArgumentType.WholeNumber, " +
                        "global::GameEngine.Scripting.AiArgumentType.Entity, " +
                        "global::GameEngine.Scripting.AiArgumentType.Vector3 },", generated);
        Assert.Contains("new global::GameEngine.Scripting.AiArgumentAttribute[] { " +
                        "new global::GameEngine.Scripting.AiArgumentAttribute(\"ticks\") " +
                        "{ Caption = \"Wait time\", Unit = \"ticks\", Default = 40u }, " +
                        "new global::GameEngine.Scripting.AiArgumentAttribute(\"post\") { Caption = \"Post\" }, " +
                        "new global::GameEngine.Scripting.AiArgumentAttribute(\"offset\") " +
                        "{ Unit = \"m\", Default = new float[] { 0f, 0f, 1.5f } } },", generated);
        Assert.Contains("global::System.Runtime.CompilerServices.Unsafe.SizeOf<global::TestGame.GuardWait.Arguments>(),",
            generated);
        Assert.Contains("global::TestGame.GuardWait.Enter(ref calls.Memory<global::TestGame.GuardWait.Memory>(index), " +
                        "calls.Context(index), in calls.Arguments<global::TestGame.GuardWait.Arguments>(index));",
            generated);
        Assert.Contains("calls.SetResult(index, global::TestGame.GuardWait.Tick(ref calls.Memory<" +
                        "global::TestGame.GuardWait.Memory>(index), calls.Context(index)));", generated);
        Assert.Contains("calls.Context(index), calls.Reason(index), in calls.Arguments<" +
                        "global::TestGame.GuardWait.Arguments>(index));", generated);
        Assert.Contains("new global::GameEngine.Scripting.AiArgumentAttribute(\"fraction\") " +
                        "{ Caption = \"Health fraction\", Default = 0.5f }", generated);
        Assert.Contains("static (agents, arguments, argumentStride, holds) =>", generated);
        Assert.Contains("holds[index] = global::TestGame.HealthBelow.Test(agents[index], in " +
                        "global::System.Runtime.InteropServices.MemoryMarshal.AsRef<global::TestGame.HealthBelow.Arguments>" +
                        "(arguments.Slice(index * argumentStride)));", generated);
    }

    /// <summary>
    /// Each wrong declaration of arguments is an error that names the fix, and registers nothing: a field of another
    /// type, a field with no [AiArgument], a default of another type, a default for an entity, two fields with one name,
    /// two structs in one class, a struct over 64 bytes and a layout of its own.
    /// </summary>
    [Fact]
    public void AiArgument_WrongDeclarationsAreErrors()
    {
        const string source = """
            using System.Runtime.InteropServices;
            using GameEngine;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [AiCondition("Loud")]
                public static class Loud
                {
                    public struct Arguments { [AiArgument("loud")] public bool Value; }
                    public static bool Test(Entity agent, in Arguments arguments) => true;
                }

                [AiCondition("Bare")]
                public static class Bare
                {
                    public struct Arguments { public uint Ticks; }
                    public static bool Test(Entity agent, in Arguments arguments) => true;
                }

                [AiCondition("Half")]
                public static class Half
                {
                    public struct Arguments { [AiArgument("ticks", Default = 2.5f)] public uint Ticks; }
                    public static bool Test(Entity agent, in Arguments arguments) => true;
                }

                [AiCondition("Pinned")]
                public static class Pinned
                {
                    public struct Arguments { [AiArgument("post", Default = 1u)] public Entity Post; }
                    public static bool Test(Entity agent, in Arguments arguments) => true;
                }

                [AiCondition("Twice")]
                public static class Twice
                {
                    public struct Arguments
                    {
                        [AiArgument("ticks")] public uint First;
                        [AiArgument("ticks")] public uint Second;
                    }
                    public static bool Test(Entity agent, in Arguments arguments) => true;
                }

                [AiTask("TwoStructs")]
                public static class TwoStructs
                {
                    public struct First { [AiArgument("a")] public uint A; }
                    public struct Second { [AiArgument("b")] public uint B; }
                    public static void Enter(in AiTaskContext context, in First arguments) { }
                    public static AiTaskStatus Tick(in AiTaskContext context, in Second arguments) => AiTaskStatus.Running;
                }

                [AiCondition("Large")]
                public static class Large
                {
                    public struct Arguments
                    {
                        [AiArgument("a")] public AssetGuid A;
                        [AiArgument("b")] public AssetGuid B;
                        [AiArgument("c")] public AssetGuid C;
                        [AiArgument("d")] public AssetGuid D;
                        [AiArgument("e")] public AssetGuid E;
                    }
                    public static bool Test(Entity agent, in Arguments arguments) => true;
                }

                [AiCondition("Packed")]
                public static class Packed
                {
                    [StructLayout(LayoutKind.Sequential, Pack = 1)]
                    public struct Arguments { [AiArgument("a")] public float A; }
                    public static bool Test(Entity agent, in Arguments arguments) => true;
                }
            }
            """;

        var (_, trees, diagnostics) = RunGenerator(source, stubsInOwnAssembly: true);

        Assert.Contains("'TestGame.Loud' has [AiCondition] but the field 'Value' of its arguments " +
                        "'TestGame.Loud.Arguments' is a 'bool'; an argument is a float, a uint",
            diagnostics.Single(d => d.Id == "GE0041").GetMessage());
        Assert.Contains("the field 'Ticks' of its arguments 'TestGame.Bare.Arguments' has no [AiArgument]; give each " +
                        "field [AiArgument(\"name\")]", diagnostics.Single(d => d.Id == "GE0042").GetMessage());
        Assert.Contains("the default of its argument 'ticks' is not a whole number of 0 or more; give a default of the " +
                        "type of the field, or no default", diagnostics.Single(d => d.Id == "GE0043").GetMessage());
        Assert.Contains("the argument 'post' is an Entity and has a default; remove the default",
            diagnostics.Single(d => d.Id == "GE0044").GetMessage());
        Assert.Contains("two fields of its arguments 'TestGame.Twice.Arguments' have the name 'ticks'; give each " +
                        "argument a name of its own", diagnostics.Single(d => d.Id == "GE0045").GetMessage());
        Assert.Contains("its methods name the arguments 'TestGame.TwoStructs.Second' and 'TestGame.TwoStructs.First'",
            diagnostics.Single(d => d.Id == "GE0046").GetMessage());
        Assert.Contains("its arguments 'TestGame.Large.Arguments' is 80 bytes; the arguments of a task or a condition " +
                        "take 64 bytes at most", diagnostics.Single(d => d.Id == "GE0047").GetMessage());
        Assert.Contains("its arguments 'TestGame.Packed.Arguments' has a layout of its own; remove [StructLayout]",
            diagnostics.Single(d => d.Id == "GE0048").GetMessage());
        Assert.DoesNotContain(trees, t => t.GetText().ToString().Contains("AiScriptNames."));
    }

    /// <summary>
    /// An arguments struct with no field is an error at compile time, with the fix: C# gives it one byte, which no
    /// argument fills.
    /// </summary>
    [Fact]
    public void AiArgument_StructWithNoFieldIsAnError()
    {
        const string source = """
            using GameEngine;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [AiCondition("Empty")]
                public static class Empty
                {
                    public struct Arguments { }
                    public static bool Test(Entity agent, in Arguments arguments) => true;
                }
            }
            """;

        var (_, trees, diagnostics) = RunGenerator(source, stubsInOwnAssembly: true);

        Assert.Contains("'TestGame.Empty' has [AiCondition] but its arguments 'TestGame.Empty.Arguments' has no " +
                        "field; give it one field with [AiArgument(\"name\")], or remove its 'in' parameter from the " +
                        "methods", diagnostics.Single(d => d.Id == "GE0042").GetMessage());
        Assert.DoesNotContain(trees, t => t.GetText().ToString().Contains("AiScriptNames."));
    }

    /// <summary>
    /// An arguments struct with [InlineArray] is an error at compile time, with the fix: the engine writes the fields
    /// in their order.
    /// </summary>
    [Fact]
    public void AiArgument_StructWithAnInlineArrayIsAnError()
    {
        const string source = """
            using System.Runtime.CompilerServices;
            using GameEngine;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [AiCondition("Repeated")]
                public static class Repeated
                {
                    [InlineArray(4)]
                    public struct Arguments { [AiArgument("value")] public float Value; }
                    public static bool Test(Entity agent, in Arguments arguments) => true;
                }
            }
            """;

        var (_, trees, diagnostics) = RunGenerator(source, stubsInOwnAssembly: true);

        Assert.Contains("its arguments 'TestGame.Repeated.Arguments' has a layout of its own; remove [InlineArray]",
            diagnostics.Single(d => d.Id == "GE0048").GetMessage());
        Assert.DoesNotContain(trees, t => t.GetText().ToString().Contains("AiScriptNames."));
    }

    /// <summary>
    /// The default of an argument compiles in each form that its type takes, a number, a whole number, an array of three
    /// numbers for a vector and the text of a GUID for an asset, and the registration holds each as a constant of the
    /// field's type.
    /// </summary>
    [Fact]
    public void AiArgument_DefaultOfEachFormCompiles()
    {
        const string source = """
            using System.Numerics;
            using GameEngine;
            using GameEngine.Scripting;

            namespace TestGame
            {
                [AiCondition("Guard")]
                public static class Guard
                {
                    public struct Arguments
                    {
                        [AiArgument("fraction", Caption = "Health fraction", Default = 0.5f)]
                        public float Fraction;

                        [AiArgument("ticks", Caption = "Wait time", Unit = "ticks", Default = 40u)]
                        public uint Ticks;

                        [AiArgument("offset", Unit = "m", Default = new[] { 0f, 0f, 1.5f })]
                        public Vector3 Offset;

                        [AiArgument("sound", Default = "00112233-4455-6677-8899-aabbccddeeff")]
                        public AssetGuid Sound;

                        [AiArgument("post", Caption = "Post")]
                        public Entity Post;
                    }

                    public static bool Test(Entity agent, in Arguments arguments) => true;
                }
            }
            """;

        var (output, trees, diagnostics) = RunGenerator(source, stubsInOwnAssembly: true);

        Assert.Empty(diagnostics);
        Assert.Empty(output.GetDiagnostics().Where(d => d.Severity == DiagnosticSeverity.Error));
        string generated = string.Join("\n", trees.Select(t => t.GetText().ToString()));
        Assert.Contains("Default = 0.5f", generated);
        Assert.Contains("Default = 40u", generated);
        Assert.Contains("Default = new float[] { 0f, 0f, 1.5f }", generated);
        Assert.Contains("Default = \"00112233-4455-6677-8899-aabbccddeeff\"", generated);
    }
}
