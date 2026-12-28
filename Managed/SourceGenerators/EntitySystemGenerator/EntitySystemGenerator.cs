#nullable enable

using System;
using System.Collections.Generic;
using System.Collections.Immutable;
using System.Linq;
using System.Text;
using System.Threading;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.CSharp;
using Microsoft.CodeAnalysis.CSharp.Syntax;

namespace GameEngine.SourceGenerators
{
    [Generator(LanguageNames.CSharp)]
    public sealed class EntitySystemGenerator : IIncrementalGenerator
    {
        // Fully-qualified metadata names for marker types.
        private const string IEntitySystemFqn = "GameEngine.Scripting.IEntitySystem";
        private const string IComponentFqn = "GameEngine.Scripting.IComponent";
        private const string WithoutAttributeFqn = "GameEngine.Scripting.WithoutAttribute";
        private const string IncludeDisabledAttributeFqn = "GameEngine.Scripting.IncludeDisabledAttribute";
        private const string StructLayoutAttributeFqn =
            "System.Runtime.InteropServices.StructLayoutAttribute";
        private const string GameSystemFqn = "GameEngine.Scripting.GameSystem";
        private const string AfterAttributeFqn = "GameEngine.Scripting.AfterAttribute";
        private const string BeforeAttributeFqn = "GameEngine.Scripting.BeforeAttribute";
        private const string SimulationSystemAttributeFqn = "GameEngine.Scripting.SimulationSystemAttribute";
        private const string UpdateEveryNRunsAttributeFqn = "GameEngine.Scripting.UpdateEveryNRunsAttribute";
        private const string UpdateRateHzAttributeFqn = "GameEngine.Scripting.UpdateRateHzAttribute";
        private const string ReadOnlyOptionalFqn = "GameEngine.Scripting.ReadOnlyOptional";
        private const string EntityCommandsFqn = "GameEngine.Scripting.EntityCommands";
        private const string EntityFqn = "GameEngine.Entity";
        private const string BuiltInComponentAttributeFqn = "GameEngine.Scripting.BuiltInComponentAttribute";
        private const uint DefaultMaxCatchUp = 4u;

        public void Initialize(IncrementalGeneratorInitializationContext context)
        {
            // Pipeline 1: Find all struct declarations that implement IEntitySystem.
            var entitySystemCandidates = context.SyntaxProvider.CreateSyntaxProvider(
                predicate: IsEntitySystemCandidate,
                transform: ExtractModel)
                .Where(static m => m != null);

            context.RegisterSourceOutput(entitySystemCandidates, EmitSourceAndDiagnostics!);

            // Pipeline 2: Find all class declarations that extend GameSystem.
            var gameSystemCandidates = context.SyntaxProvider.CreateSyntaxProvider(
                predicate: IsGameSystemCandidate,
                transform: ExtractGameSystemModel)
                .Where(static m => m != null);

            context.RegisterSourceOutput(gameSystemCandidates, EmitGameSystemSourceAndDiagnostics!);

            // Pipeline 3: Export a field schema for every IComponent struct into one
            // per-assembly registration hub (collected — one emission per compilation).
            var componentSchemaCandidates = context.SyntaxProvider.CreateSyntaxProvider(
                predicate: ComponentSchemaPipeline.IsComponentCandidate,
                transform: ComponentSchemaPipeline.ExtractComponentModel)
                .Where(static m => m != null)
                .Collect();

            context.RegisterSourceOutput(componentSchemaCandidates, ComponentSchemaPipeline.EmitComponentSchemas);

            // Pipeline 4: register the AI input, condition, task and event of each [AiInput], [AiCondition],
            // [AiTask] and [AiEvent] class at assembly load.
            AiNamesPipeline.Register(context);
        }

        /// <summary>
        /// Fast syntactic filter: struct declarations with at least one base type.
        /// </summary>
        private static bool IsEntitySystemCandidate(SyntaxNode node, CancellationToken ct)
        {
            return node is StructDeclarationSyntax sds
                && sds.BaseList != null
                && sds.BaseList.Types.Count > 0;
        }

        /// <summary>
        /// Semantic extraction: validate the struct implements IEntitySystem and build the model.
        /// </summary>
        private static EntitySystemModel? ExtractModel(
            GeneratorSyntaxContext ctx, CancellationToken ct)
        {
            var structSyntax = (StructDeclarationSyntax)ctx.Node;
            var structSymbol = ctx.SemanticModel.GetDeclaredSymbol(structSyntax, ct);
            if (structSymbol == null || !IsFirstPartWithBaseList(structSymbol, structSyntax, ct))
                return null;

            // Check if the struct implements IEntitySystem.
            var entitySystemInterface = ctx.SemanticModel.Compilation
                .GetTypeByMetadataName(IEntitySystemFqn);
            if (entitySystemInterface == null)
                return null;

            bool implementsInterface = false;
            foreach (var iface in structSymbol.AllInterfaces)
            {
                if (SymbolEqualityComparer.Default.Equals(iface, entitySystemInterface))
                {
                    implementsInterface = true;
                    break;
                }
            }
            if (!implementsInterface)
                return null;

            var componentInterface = ctx.SemanticModel.Compilation
                .GetTypeByMetadataName(IComponentFqn);

            var model = new EntitySystemModel();
            model.StructName = structSymbol.Name;
            model.Namespace = structSymbol.ContainingNamespace.IsGlobalNamespace
                ? null
                : structSymbol.ContainingNamespace.ToDisplayString();
            model.FullName = structSymbol.ToDisplayString();
            model.StructLocation = structSyntax.Identifier.GetLocation();
            model.IsPartial = structSyntax.Modifiers.Any(SyntaxKind.PartialKeyword);
            model.IsNested = structSymbol.ContainingType != null;

            // Check for instance fields (GE0016).
            foreach (var member in structSymbol.GetMembers())
            {
                if (member is IFieldSymbol field && !field.IsStatic && !field.IsImplicitlyDeclared)
                {
                    model.HasInstanceFields = true;
                    model.InstanceFieldLocation = field.Locations.FirstOrDefault();
                    break;
                }
            }

            // Extract Order property override.
            model.Order = 0;
            foreach (var member in structSymbol.GetMembers())
            {
                if (member is IPropertySymbol prop && prop.Name == "Order" && !prop.IsStatic)
                {
                    // Try to extract the constant value from the getter.
                    // This is best-effort for simple `int Order => N;` patterns.
                    var propSyntaxRefs = prop.DeclaringSyntaxReferences;
                    foreach (var syntaxRef in propSyntaxRefs)
                    {
                        var propSyntax = syntaxRef.GetSyntax(ct);
                        if (propSyntax is PropertyDeclarationSyntax pds
                            && pds.ExpressionBody != null)
                        {
                            var constValue = ctx.SemanticModel.Compilation.GetSemanticModel(pds.SyntaxTree)
                                .GetConstantValue(pds.ExpressionBody.Expression, ct);
                            if (constValue.HasValue && constValue.Value is int orderVal)
                            {
                                model.Order = orderVal;
                            }
                        }
                    }
                    break;
                }
            }

            model.IncludesDisabled = structSymbol.GetAttributes().Any(
                attr => attr.AttributeClass?.ToDisplayString() == IncludeDisabledAttributeFqn);

            // Extract [Without] attribute.
            model.ExcludedComponents = new List<ComponentTypeInfo>();
            foreach (var attr in structSymbol.GetAttributes())
            {
                if (attr.AttributeClass?.ToDisplayString() == WithoutAttributeFqn)
                {
                    foreach (var arg in attr.ConstructorArguments)
                    {
                        if (arg.Kind == TypedConstantKind.Array)
                        {
                            foreach (var element in arg.Values)
                            {
                                if (element.Value is INamedTypeSymbol excludedType)
                                {
                                    string? builtInName = null;
                                    foreach (var excAttr in excludedType.GetAttributes())
                                    {
                                        if (excAttr.AttributeClass?.ToDisplayString()
                                            == BuiltInComponentAttributeFqn
                                            && excAttr.ConstructorArguments.Length > 0)
                                        {
                                            builtInName =
                                                excAttr.ConstructorArguments[0].Value as string;
                                            break;
                                        }
                                    }
                                    model.ExcludedComponents.Add(new ComponentTypeInfo
                                    {
                                        TypeName = excludedType.Name,
                                        TypeNamespace = excludedType.ContainingNamespace
                                            .IsGlobalNamespace
                                            ? null
                                            : excludedType.ContainingNamespace.ToDisplayString(),
                                        FullName = excludedType.ToDisplayString(),
                                        QualifiedName = excludedType.ToDisplayString(SymbolDisplayFormat.FullyQualifiedFormat),
                                        BuiltInNativeName = builtInName,
                                    });
                                }
                            }
                        }
                    }
                }
            }

            // Extract [After] and [Before] attributes.
            model.RunAfter = new List<string>();
            model.RunBefore = new List<string>();
            foreach (var attr in structSymbol.GetAttributes())
            {
                var attrName = attr.AttributeClass?.ToDisplayString();
                if (attrName == AfterAttributeFqn)
                {
                    if (attr.ConstructorArguments.Length > 0
                        && attr.ConstructorArguments[0].Value is INamedTypeSymbol afterType)
                    {
                        model.RunAfter.Add(afterType.ToDisplayString());
                    }
                }
                else if (attrName == BeforeAttributeFqn)
                {
                    if (attr.ConstructorArguments.Length > 0
                        && attr.ConstructorArguments[0].Value is INamedTypeSymbol beforeType)
                    {
                        model.RunBefore.Add(beforeType.ToDisplayString());
                    }
                }
                else if (attrName == SimulationSystemAttributeFqn)
                {
                    model.IsSimulation = true;
                }
                else if (attrName == UpdateEveryNRunsAttributeFqn)
                {
                    if (model.RateAttributeCount > 0)
                        model.InvalidRateReason = "cannot combine [UpdateEveryNRuns] with [UpdateRateHz]; keep only one rate attribute on the system";
                    model.RateAttributeCount++;
                    if (attr.ConstructorArguments.Length == 1
                        && attr.ConstructorArguments[0].Value is uint everyNRuns)
                    {
                        if (everyNRuns == 0u)
                        {
                            model.InvalidRateReason = "everyNRuns must be >= 1; pass a positive divisor";
                        }
                        else if (everyNRuns > 1u)
                        {
                            model.RateKind = 1;
                            model.RateDivisor = everyNRuns;
                        }
                    }
                }
                else if (attrName == UpdateRateHzAttributeFqn)
                {
                    if (model.RateAttributeCount > 0)
                        model.InvalidRateReason = "cannot combine [UpdateEveryNRuns] with [UpdateRateHz]; keep only one rate attribute on the system";
                    model.RateAttributeCount++;
                    if (attr.ConstructorArguments.Length >= 1
                        && attr.ConstructorArguments[0].Value is double rateHz)
                    {
                        byte rateTime = 0;
                        uint maxCatchUp = DefaultMaxCatchUp;
                        if (attr.ConstructorArguments.Length == 2
                            && attr.ConstructorArguments[1].Value is uint capArg)
                        {
                            maxCatchUp = capArg;
                        }
                        else if (attr.ConstructorArguments.Length >= 3)
                        {
                            if (attr.ConstructorArguments[1].Value is byte timeByte)
                                rateTime = timeByte;
                            if (attr.ConstructorArguments[2].Value is uint cap3)
                                maxCatchUp = cap3;
                        }
                        double period = rateHz > 0.0 ? (1.0 / rateHz) : 0.0;
                        float stepDelta = (float)period;
                        if (double.IsNaN(rateHz) || double.IsInfinity(rateHz) || rateHz <= 0.0
                            || double.IsNaN(period) || double.IsInfinity(period) || period <= 0.0
                            || float.IsNaN(stepDelta) || float.IsInfinity(stepDelta) || stepDelta <= 0.0f)
                        {
                            model.InvalidRateReason = "rateHz must be finite and greater than 0 with a representable float step period; pass a positive finite rate in Hz";
                        }
                        else if (maxCatchUp == 0u)
                        {
                            model.InvalidRateReason = "maxCatchUp must be >= 1; pass a positive catch-up step cap";
                        }
                        else
                        {
                            model.RateKind = 2;
                            model.RateHz = rateHz;
                            model.RateTime = rateTime;
                            model.RateMaxCatchUp = maxCatchUp;
                        }
                    }
                }
            }

            if (model.InvalidRateReason == null && model.IsSimulation && model.RateKind == 2 && model.RateTime == 1)
            {
                model.InvalidRateReason = "a simulation system always uses the fixed step; remove SystemTime.Real";
            }

            // Find Execute methods.
            var executeMethods = new List<IMethodSymbol>();
            foreach (var member in structSymbol.GetMembers())
            {
                if (member is IMethodSymbol method && method.Name == "Execute")
                {
                    executeMethods.Add(method);
                }
            }

            model.ExecuteMethodCount = executeMethods.Count;

            if (executeMethods.Count == 1)
            {
                var executeMethod = executeMethods[0];
                model.ExecuteLocation = executeMethod.Locations.FirstOrDefault();
                model.ExecuteIsStatic = executeMethod.IsStatic;
                model.ExecuteIsGeneric = executeMethod.IsGenericMethod;
                model.ExecuteIsAsync = executeMethod.IsAsync;

                // Extract parameters.
                model.Parameters = new List<ExecuteParameter>();
                foreach (var param in executeMethod.Parameters)
                {
                    var ep = new ExecuteParameter();
                    ep.Name = param.Name;
                    ep.TypeName = param.Type.Name;
                    ep.TypeNamespace = param.Type.ContainingNamespace?.IsGlobalNamespace == true
                        ? null
                        : param.Type.ContainingNamespace?.ToDisplayString();
                    ep.FullTypeName = param.Type.ToDisplayString();
                    ep.QualifiedTypeName = param.Type.ToDisplayString(SymbolDisplayFormat.FullyQualifiedFormat);
                    ep.RefKind = param.RefKind;
                    ep.Location = param.Locations.FirstOrDefault();

                    // Determine parameter role.
                    if (param.Type.SpecialType == SpecialType.System_Single
                        && (param.Name == "deltaTime"
                            || (model.IsSimulation && param.Name == "fixedDeltaTime")))
                    {
                        ep.Role = ParameterRole.DeltaTime;
                    }
                    else if (param.Type.ToDisplayString() == EntityFqn)
                    {
                        ep.Role = ParameterRole.EntityId;
                    }
                    else if (param.Type.ToDisplayString() == EntityCommandsFqn)
                    {
                        ep.Role = ParameterRole.EntityCommands;
                    }
                    else if (param.Type is INamedTypeSymbol namedOpt
                        && namedOpt.IsGenericType
                        && namedOpt.OriginalDefinition.ToDisplayString()
                            == ReadOnlyOptionalFqn + "<T>")
                    {
                        // ReadOnlyOptional<T> parameter — extract inner type T.
                        ep.Role = ParameterRole.OptionalReadOnlyComponent;
                        var innerType = namedOpt.TypeArguments[0];
                        ep.InnerFullTypeName = innerType.ToDisplayString();
                        ep.QualifiedTypeName = innerType.ToDisplayString(SymbolDisplayFormat.FullyQualifiedFormat);
                        ep.RefKind = param.RefKind;

                        bool isComponent = false;
                        if (componentInterface != null)
                        {
                            foreach (var iface in innerType.AllInterfaces)
                            {
                                if (SymbolEqualityComparer.Default.Equals(
                                    iface, componentInterface))
                                {
                                    isComponent = true;
                                    break;
                                }
                            }
                        }
                        ep.ImplementsIComponent = isComponent;
                        ep.IsUnmanaged = innerType.IsUnmanagedType;

                        ep.HasStructLayout = false;
                        if (innerType is INamedTypeSymbol innerNamed)
                        {
                            foreach (var attr in innerNamed.GetAttributes())
                            {
                                if (attr.AttributeClass?.ToDisplayString()
                                    == StructLayoutAttributeFqn)
                                {
                                    ep.HasStructLayout = true;
                                }
                                else if (attr.AttributeClass?.ToDisplayString()
                                    == BuiltInComponentAttributeFqn
                                    && attr.ConstructorArguments.Length > 0)
                                {
                                    ep.InnerBuiltInNativeName =
                                        attr.ConstructorArguments[0].Value as string;
                                }
                            }
                        }
                    }
                    else
                    {
                        // Check if it implements IComponent.
                        bool isComponent = false;
                        if (componentInterface != null)
                        {
                            foreach (var iface in param.Type.AllInterfaces)
                            {
                                if (SymbolEqualityComparer.Default.Equals(
                                    iface, componentInterface))
                                {
                                    isComponent = true;
                                    break;
                                }
                            }
                        }
                        ep.ImplementsIComponent = isComponent;
                        ep.IsUnmanaged = param.Type.IsUnmanagedType;
                        ep.Role = ParameterRole.Component;

                        // Check for [StructLayout] on the component type.
                        ep.HasStructLayout = false;
                        if (param.Type is INamedTypeSymbol namedType)
                        {
                            foreach (var attr in namedType.GetAttributes())
                            {
                                if (attr.AttributeClass?.ToDisplayString()
                                    == StructLayoutAttributeFqn)
                                {
                                    ep.HasStructLayout = true;
                                }
                                else if (attr.AttributeClass?.ToDisplayString()
                                    == BuiltInComponentAttributeFqn
                                    && attr.ConstructorArguments.Length > 0)
                                {
                                    ep.BuiltInNativeName =
                                        attr.ConstructorArguments[0].Value as string;
                                }
                            }

                            // A ref of an engine component's mirror writes into the chunk with no merge
                            // (GE0027, GE0028).
                            if (ep.BuiltInNativeName != null && param.RefKind == RefKind.Ref)
                            {
                                ep.IsEngineOwnedMirror = namedType.IsReadOnly;
                                if (HasEngineKeptFields(namedType))
                                    ep.WholeValueAssignment = FindWholeValueAssignment(executeMethod, param.Name);
                            }
                        }
                    }

                    model.Parameters.Add(ep);
                }
            }
            else if (executeMethods.Count > 1)
            {
                model.ExecuteLocation = executeMethods[0].Locations.FirstOrDefault();
            }

            return model;
        }

        // -----------------------------------------------------------------------
        // GameSystem pipeline
        // -----------------------------------------------------------------------

        /// <summary>
        /// Fast syntactic filter: class declarations with at least one base type.
        /// </summary>
        private static bool IsGameSystemCandidate(SyntaxNode node, CancellationToken ct)
        {
            return node is ClassDeclarationSyntax cds
                && cds.BaseList != null
                && cds.BaseList.Types.Count > 0;
        }

        /// <summary>
        /// Semantic extraction: validate the class extends GameSystem and build the model.
        /// </summary>
        private static GameSystemModel? ExtractGameSystemModel(
            GeneratorSyntaxContext ctx, CancellationToken ct)
        {
            var classSyntax = (ClassDeclarationSyntax)ctx.Node;
            var classSymbol = ctx.SemanticModel.GetDeclaredSymbol(classSyntax, ct);
            if (classSymbol == null || !IsFirstPartWithBaseList(classSymbol, classSyntax, ct))
                return null;

            // Must not be abstract — we only generate for concrete subclasses.
            if (classSymbol.IsAbstract)
                return null;

            // Walk the BaseType chain to check if it eventually reaches GameSystem.
            var gameSystemType = ctx.SemanticModel.Compilation
                .GetTypeByMetadataName(GameSystemFqn);
            if (gameSystemType == null)
                return null;

            bool extendsGameSystem = false;
            var current = classSymbol.BaseType;
            while (current != null)
            {
                if (SymbolEqualityComparer.Default.Equals(current, gameSystemType))
                {
                    extendsGameSystem = true;
                    break;
                }
                current = current.BaseType;
            }
            if (!extendsGameSystem)
                return null;

            var model = new GameSystemModel();
            model.ClassName = classSymbol.Name;
            model.Namespace = classSymbol.ContainingNamespace.IsGlobalNamespace
                ? null
                : classSymbol.ContainingNamespace.ToDisplayString();
            model.FullName = classSymbol.ToDisplayString();
            model.ClassLocation = classSyntax.Identifier.GetLocation();
            model.IsPartial = classSyntax.Modifiers.Any(SyntaxKind.PartialKeyword);
            model.IsNested = classSymbol.ContainingType != null;

            // Check for a public parameterless constructor.
            // If no constructors are declared, the compiler provides a default public one.
            bool hasExplicitConstructors = false;
            bool hasPublicParameterless = false;
            foreach (var member in classSymbol.InstanceConstructors)
            {
                if (member.IsImplicitlyDeclared)
                    continue;
                hasExplicitConstructors = true;
                if (member.DeclaredAccessibility == Accessibility.Public
                    && member.Parameters.Length == 0)
                {
                    hasPublicParameterless = true;
                }
            }
            model.HasPublicParameterlessConstructor = !hasExplicitConstructors || hasPublicParameterless;

            // Extract Order property override (same best-effort as IEntitySystem).
            model.Order = 0;
            foreach (var member in classSymbol.GetMembers())
            {
                if (member is IPropertySymbol prop && prop.Name == "Order" && !prop.IsStatic)
                {
                    var propSyntaxRefs = prop.DeclaringSyntaxReferences;
                    foreach (var syntaxRef in propSyntaxRefs)
                    {
                        var propSyntax = syntaxRef.GetSyntax(ct);
                        if (propSyntax is PropertyDeclarationSyntax pds
                            && pds.ExpressionBody != null)
                        {
                            var constValue = ctx.SemanticModel.Compilation.GetSemanticModel(pds.SyntaxTree)
                                .GetConstantValue(pds.ExpressionBody.Expression, ct);
                            if (constValue.HasValue && constValue.Value is int orderVal)
                            {
                                model.Order = orderVal;
                            }
                        }
                    }
                    break;
                }
            }

            // Extract [After] and [Before] attributes.
            model.RunAfter = new List<string>();
            model.RunBefore = new List<string>();
            foreach (var attr in classSymbol.GetAttributes())
            {
                var attrName = attr.AttributeClass?.ToDisplayString();
                if (attrName == AfterAttributeFqn)
                {
                    if (attr.ConstructorArguments.Length > 0
                        && attr.ConstructorArguments[0].Value is INamedTypeSymbol afterType)
                    {
                        model.RunAfter.Add(afterType.ToDisplayString());
                    }
                }
                else if (attrName == BeforeAttributeFqn)
                {
                    if (attr.ConstructorArguments.Length > 0
                        && attr.ConstructorArguments[0].Value is INamedTypeSymbol beforeType)
                    {
                        model.RunBefore.Add(beforeType.ToDisplayString());
                    }
                }
            }

            return model;
        }

        /// <summary>
        /// Emit source code and diagnostics for a single GameSystem subclass.
        /// </summary>
        private static void EmitGameSystemSourceAndDiagnostics(
            SourceProductionContext ctx, GameSystemModel model)
        {
            var diagnostics = new List<Diagnostic>();
            // Every diagnostic below blocks code generation, whether it is reported as an
            // error (GE0018 — the type is unusable) or a warning (GE0017/GE0019 — the type
            // still runs through reflection discovery, just unregistered).
            bool cannotGenerate = false;

            // GE0017: must be partial class.
            if (!model.IsPartial)
            {
                diagnostics.Add(Diagnostic.Create(
                    Diagnostics.GE0017_GameSystemMustBePartialClass,
                    model.ClassLocation,
                    model.ClassName));
                cannotGenerate = true;
            }

            // GE0019: must not be a nested type.
            if (model.IsNested)
            {
                diagnostics.Add(Diagnostic.Create(
                    Diagnostics.GE0019_GameSystemMustNotBeNested,
                    model.ClassLocation,
                    model.ClassName));
                cannotGenerate = true;
            }

            // GE0018: must have a public parameterless constructor.
            if (!model.HasPublicParameterlessConstructor)
            {
                diagnostics.Add(Diagnostic.Create(
                    Diagnostics.GE0018_GameSystemNoParameterlessConstructor,
                    model.ClassLocation,
                    model.ClassName));
                cannotGenerate = true;
            }

            foreach (var diag in diagnostics)
            {
                ctx.ReportDiagnostic(diag);
            }

            if (cannotGenerate)
                return;

            var source = GenerateGameSystemSource(model);
            var fileName = model.Namespace != null
                ? $"{model.Namespace}.{model.ClassName}.GameSystem"
                : $"{model.ClassName}.GameSystem";
            ctx.AddSource(HintName(fileName), source);
        }

        /// <summary>
        /// Generates the companion partial class source code for a GameSystem subclass.
        /// </summary>
        private static string GenerateGameSystemSource(GameSystemModel model)
        {
            var sb = new StringBuilder(512);

            sb.AppendLine("// <auto-generated/>");
            sb.AppendLine();

            bool hasNamespace = model.Namespace != null;
            if (hasNamespace)
            {
                sb.Append("namespace ");
                sb.AppendLine(model.Namespace);
                sb.AppendLine("{");
            }

            string indent = hasNamespace ? "    " : "";
            string indent2 = indent + "    ";
            string indent3 = indent2 + "    ";

            sb.Append(indent);
            sb.Append("partial class ");
            sb.AppendLine(model.ClassName);
            sb.Append(indent);
            sb.AppendLine("{");

            sb.Append(indent2);
            sb.AppendLine("[global::System.Runtime.CompilerServices.ModuleInitializer]");
            sb.Append(indent2);
            sb.AppendLine("internal static void __RegisterGameSystem()");
            sb.Append(indent2);
            sb.AppendLine("{");

            sb.Append(indent3);
            sb.AppendLine("global::GameEngine.Scripting.Runtime.GameSystemRunner.RegisterGameSystem(");
            sb.Append(indent3);
            sb.Append("    \"");
            sb.Append(model.FullName);
            sb.AppendLine("\",");
            sb.Append(indent3);
            sb.Append("    () => new global::");
            sb.Append(model.FullName);
            sb.AppendLine("(),");
            sb.Append(indent3);
            sb.Append("    ");
            sb.Append(model.Order.ToString());

            bool hasRunAfter = model.RunAfter != null && model.RunAfter.Count > 0;
            bool hasRunBefore = model.RunBefore != null && model.RunBefore.Count > 0;

            if (hasRunAfter || hasRunBefore)
            {
                sb.AppendLine(",");
                sb.Append(indent3);
                if (hasRunAfter)
                {
                    sb.Append("    runAfter: new[] { ");
                    for (int ra = 0; ra < model.RunAfter!.Count; ra++)
                    {
                        if (ra > 0) sb.Append(", ");
                        sb.Append("\"");
                        sb.Append(model.RunAfter[ra]);
                        sb.Append("\"");
                    }
                    sb.Append(" }");
                }
                else
                {
                    sb.Append("    runAfter: null");
                }

                if (hasRunBefore)
                {
                    sb.AppendLine(",");
                    sb.Append(indent3);
                    sb.Append("    runBefore: new[] { ");
                    for (int rb = 0; rb < model.RunBefore!.Count; rb++)
                    {
                        if (rb > 0) sb.Append(", ");
                        sb.Append("\"");
                        sb.Append(model.RunBefore[rb]);
                        sb.Append("\"");
                    }
                    sb.Append(" }");
                }
            }

            sb.AppendLine(");");

            sb.Append(indent2);
            sb.AppendLine("}");

            sb.Append(indent);
            sb.AppendLine("}");

            if (hasNamespace)
            {
                sb.AppendLine("}");
            }

            return sb.ToString();
        }

        // Each part of a type that has a base list is a candidate of its own; only the first one gives the output.
        private static bool IsFirstPartWithBaseList(
            INamedTypeSymbol type, TypeDeclarationSyntax part, CancellationToken ct) =>
            type.DeclaringSyntaxReferences.Select(reference => reference.GetSyntax(ct))
                .First(syntax => syntax is TypeDeclarationSyntax { BaseList: not null }) == part;

        /// <summary>
        /// The hint name of the generated file <paramref name="fileName"/>. Roslyn compares hint names without case and
        /// throws on the second of two equal ones, so the name carries a hash (FNV-1a) of its exact text.
        /// </summary>
        internal static string HintName(string fileName)
        {
            const uint kFnvOffsetBasis = 2166136261;
            const uint kFnvPrime = 16777619;
            uint hash = kFnvOffsetBasis;
            foreach (char character in fileName)
                hash = unchecked((hash ^ character) * kFnvPrime);
            return $"{fileName}.{hash:x8}.g.cs";
        }

        /// <summary>
        /// Converts a fully-qualified type name to a valid C# identifier for use in
        /// generated field/variable names. Replaces dots and plus signs with underscores.
        /// E.g., "MyGame.Physics.Position" → "MyGame_Physics_Position"
        /// </summary>
        private static string MangledName(string fullTypeName)
        {
            // Replace characters that are invalid in C# identifiers.
            // Handles namespaces (.), nested types (+), and generics (<, >, ,).
            var sb = new StringBuilder(fullTypeName.Length);
            foreach (char c in fullTypeName)
            {
                if (char.IsLetterOrDigit(c) || c == '_')
                    sb.Append(c);
                else
                    sb.Append('_');
            }
            return sb.ToString();
        }

        /// <summary>
        /// True when an engine component's mirror holds bytes the engine keeps: a field the mirror does not let a
        /// script write. The component mirror emitter (Tools/ComponentScanner/ComponentMirror.h) writes such a field
        /// as a readonly field, or as a private field with no settable property of its member name (a hidden field;
        /// a read-only enum or text field). A private field behind a settable property (an enum or a text field) is
        /// writable.
        /// </summary>
        private static bool HasEngineKeptFields(INamedTypeSymbol type)
        {
            foreach (var member in type.GetMembers())
            {
                if (member is not IFieldSymbol field || field.IsStatic || field.IsImplicitlyDeclared)
                    continue;
                if (field.IsReadOnly)
                    return true;
                if (field.DeclaredAccessibility == Accessibility.Public)
                    continue;
                string memberName = field.Name.StartsWith("m_", StringComparison.Ordinal) ? field.Name.Substring(2) : field.Name;
                bool settable = type.GetMembers(memberName).OfType<IPropertySymbol>()
                    .Any(p => p.SetMethod != null && p.DeclaredAccessibility == Accessibility.Public);
                if (!settable)
                    return true;
            }
            return false;
        }

        /// <summary>
        /// The first whole-value assignment to <paramref name="parameter"/> in the body of <paramref name="method"/>
        /// (<c>renderer = saved;</c>), or null. A <c>ref</c> reassignment (<c>p = ref other;</c>) writes no bytes.
        /// </summary>
        private static Location? FindWholeValueAssignment(IMethodSymbol method, string parameter)
        {
            foreach (var reference in method.DeclaringSyntaxReferences)
            {
                foreach (var assignment in reference.GetSyntax().DescendantNodes().OfType<AssignmentExpressionSyntax>())
                {
                    if (assignment.IsKind(SyntaxKind.SimpleAssignmentExpression)
                        && assignment.Left is IdentifierNameSyntax target
                        && target.Identifier.ValueText == parameter
                        && assignment.Right is not RefExpressionSyntax)
                    {
                        return assignment.GetLocation();
                    }
                }
            }
            return null;
        }

        /// <summary>
        /// Emit source code and diagnostics for a single IEntitySystem struct.
        /// </summary>
        private static void EmitSourceAndDiagnostics(
            SourceProductionContext ctx, EntitySystemModel model)
        {
            var diagnostics = new List<Diagnostic>();
            bool hasErrors = false;

            // GE0001: must be partial struct.
            if (!model.IsPartial)
            {
                diagnostics.Add(Diagnostic.Create(
                    Diagnostics.GE0001_MustBePartialStruct,
                    model.StructLocation,
                    model.StructName));
                hasErrors = true;
            }

            // GE0013: must not be nested.
            if (model.IsNested)
            {
                diagnostics.Add(Diagnostic.Create(
                    Diagnostics.GE0013_MustNotBeNested,
                    model.StructLocation,
                    model.StructName));
                hasErrors = true;
            }

            // GE0051: invalid rate attribute.
            if (model.InvalidRateReason != null)
            {
                diagnostics.Add(Diagnostic.Create(
                    Diagnostics.GE0051_InvalidUpdateRate,
                    model.StructLocation,
                    model.StructName,
                    model.InvalidRateReason));
                hasErrors = true;
            }

            // GE0002: no Execute method.
            if (model.ExecuteMethodCount == 0)
            {
                diagnostics.Add(Diagnostic.Create(
                    Diagnostics.GE0002_NoExecuteMethod,
                    model.StructLocation,
                    model.StructName));
                hasErrors = true;
            }

            // GE0008: multiple Execute methods.
            if (model.ExecuteMethodCount > 1)
            {
                diagnostics.Add(Diagnostic.Create(
                    Diagnostics.GE0008_MultipleExecuteMethods,
                    model.ExecuteLocation ?? model.StructLocation,
                    model.StructName));
                hasErrors = true;
            }

            if (model.ExecuteMethodCount == 1)
            {
                // GE0010: Execute must not be static.
                if (model.ExecuteIsStatic)
                {
                    diagnostics.Add(Diagnostic.Create(
                        Diagnostics.GE0010_ExecuteMustNotBeStatic,
                        model.ExecuteLocation ?? model.StructLocation,
                        model.StructName));
                    hasErrors = true;
                }

                // GE0009: Execute must not be generic.
                if (model.ExecuteIsGeneric)
                {
                    diagnostics.Add(Diagnostic.Create(
                        Diagnostics.GE0009_ExecuteMustNotBeGeneric,
                        model.ExecuteLocation ?? model.StructLocation,
                        model.StructName));
                    hasErrors = true;
                }

                // GE0011: Execute must not be async.
                if (model.ExecuteIsAsync)
                {
                    diagnostics.Add(Diagnostic.Create(
                        Diagnostics.GE0011_ExecuteMustNotBeAsync,
                        model.ExecuteLocation ?? model.StructLocation,
                        model.StructName));
                    hasErrors = true;
                }

                // Validate parameters.
                var componentParams = new List<ExecuteParameter>();
                var optionalParams = new List<ExecuteParameter>();
                bool hasDeltaTime = false;
                bool hasEntityId = false;
                bool hasEntityCommands = false;
                var seenComponentTypes = new HashSet<string>();

                if (model.Parameters != null)
                {
                    foreach (var param in model.Parameters)
                    {
                        if (param.Role == ParameterRole.DeltaTime)
                        {
                            hasDeltaTime = true;
                            continue;
                        }
                        if (param.Role == ParameterRole.EntityId)
                        {
                            hasEntityId = true;
                            continue;
                        }

                        if (param.Role == ParameterRole.EntityCommands)
                        {
                            // GE0023: EntityCommands must not be passed by ref or in.
                            if (param.RefKind == RefKind.Ref || param.RefKind == RefKind.In)
                            {
                                diagnostics.Add(Diagnostic.Create(
                                    Diagnostics.GE0023_EntityCommandsByRef,
                                    param.Location ?? model.ExecuteLocation ?? model.StructLocation));
                                hasErrors = true;
                                continue;
                            }

                            // GE0024: Multiple EntityCommands parameters.
                            if (hasEntityCommands)
                            {
                                diagnostics.Add(Diagnostic.Create(
                                    Diagnostics.GE0024_MultipleEntityCommands,
                                    param.Location ?? model.ExecuteLocation ?? model.StructLocation,
                                    model.StructName));
                                hasErrors = true;
                                continue;
                            }

                            hasEntityCommands = true;
                            continue;
                        }

                        if (param.Role == ParameterRole.OptionalReadOnlyComponent)
                        {
                            string innerTypeName = param.InnerFullTypeName ?? param.FullTypeName;

                            // GE0022: ReadOnlyOptional<T> must not be passed by ref or in.
                            if (param.RefKind == RefKind.Ref || param.RefKind == RefKind.In)
                            {
                                diagnostics.Add(Diagnostic.Create(
                                    Diagnostics.GE0022_OptionalByRef,
                                    param.Location ?? model.ExecuteLocation ?? model.StructLocation,
                                    innerTypeName));
                                hasErrors = true;
                                continue;
                            }

                            // GE0020: inner type must implement IComponent.
                            if (!param.ImplementsIComponent)
                            {
                                diagnostics.Add(Diagnostic.Create(
                                    Diagnostics.GE0020_OptionalNotIComponent,
                                    param.Location ?? model.ExecuteLocation ?? model.StructLocation,
                                    innerTypeName));
                                hasErrors = true;
                                continue;
                            }

                            // GE0003: inner type must be unmanaged.
                            if (!param.IsUnmanaged)
                            {
                                diagnostics.Add(Diagnostic.Create(
                                    Diagnostics.GE0003_NotUnmanaged,
                                    param.Location ?? model.ExecuteLocation ?? model.StructLocation,
                                    innerTypeName));
                                hasErrors = true;
                                continue;
                            }

                            // GE0021: same type as both required and optional.
                            if (seenComponentTypes.Contains(innerTypeName))
                            {
                                diagnostics.Add(Diagnostic.Create(
                                    Diagnostics.GE0021_DuplicateRequiredOptional,
                                    param.Location ?? model.ExecuteLocation ?? model.StructLocation,
                                    innerTypeName));
                                hasErrors = true;
                                continue;
                            }
                            seenComponentTypes.Add(innerTypeName);

                            // GE0005: missing [StructLayout].
                            // Skip for [BuiltInComponent] types — the C# compiler elides
                            // [StructLayout(Sequential)] for structs that are already sequential,
                            // so GetAttributes() won't find it on types from external assemblies.
                            if (!param.HasStructLayout && param.InnerBuiltInNativeName == null)
                            {
                                diagnostics.Add(Diagnostic.Create(
                                    Diagnostics.GE0005_MissingStructLayout,
                                    param.Location ?? model.ExecuteLocation ?? model.StructLocation,
                                    innerTypeName));
                                hasErrors = true;
                            }

                            optionalParams.Add(param);
                            continue;
                        }

                        // Component parameter validation.
                        // GE0004: must implement IComponent.
                        if (!param.ImplementsIComponent)
                        {
                            diagnostics.Add(Diagnostic.Create(
                                Diagnostics.GE0004_NotIComponent,
                                param.Location ?? model.ExecuteLocation ?? model.StructLocation,
                                param.FullTypeName));
                            hasErrors = true;
                            continue;
                        }

                        // GE0003: must be unmanaged.
                        if (!param.IsUnmanaged)
                        {
                            diagnostics.Add(Diagnostic.Create(
                                Diagnostics.GE0003_NotUnmanaged,
                                param.Location ?? model.ExecuteLocation ?? model.StructLocation,
                                param.FullTypeName));
                            hasErrors = true;
                            continue;
                        }

                        // GE0012: component passed by value (not ref/in).
                        if (param.RefKind != RefKind.Ref && param.RefKind != RefKind.In)
                        {
                            diagnostics.Add(Diagnostic.Create(
                                Diagnostics.GE0012_ComponentByValue,
                                param.Location ?? model.ExecuteLocation ?? model.StructLocation,
                                param.Name,
                                param.FullTypeName));
                            hasErrors = true;
                            continue;
                        }

                        // GE0015: duplicate component type.
                        if (!seenComponentTypes.Add(param.FullTypeName))
                        {
                            diagnostics.Add(Diagnostic.Create(
                                Diagnostics.GE0015_DuplicateComponent,
                                param.Location ?? model.ExecuteLocation ?? model.StructLocation,
                                param.FullTypeName));
                            hasErrors = true;
                            continue;
                        }

                        // GE0005: missing [StructLayout] (error — risks silent data corruption).
                        // Skip for [BuiltInComponent] types — the C# compiler elides
                        // [StructLayout(Sequential)] for default-sequential structs.
                        if (!param.HasStructLayout && param.BuiltInNativeName == null)
                        {
                            diagnostics.Add(Diagnostic.Create(
                                Diagnostics.GE0005_MissingStructLayout,
                                param.Location ?? model.ExecuteLocation ?? model.StructLocation,
                                param.FullTypeName));
                            hasErrors = true;
                        }

                        // GE0027: a ref of a component the engine owns.
                        if (param.IsEngineOwnedMirror)
                        {
                            diagnostics.Add(Diagnostic.Create(
                                Diagnostics.GE0027_RefOfEngineOwnedComponent,
                                param.Location ?? model.ExecuteLocation ?? model.StructLocation,
                                param.Name,
                                param.TypeName));
                            hasErrors = true;
                        }
                        // GE0028: a whole-value write over the bytes the engine keeps.
                        else if (param.WholeValueAssignment != null)
                        {
                            diagnostics.Add(Diagnostic.Create(
                                Diagnostics.GE0028_WholeValueWriteOfEngineFields,
                                param.WholeValueAssignment,
                                param.Name,
                                param.TypeName));
                            hasErrors = true;
                        }

                        componentParams.Add(param);
                    }
                }

                // GE0006: no required component parameters (optional-only not allowed).
                if (componentParams.Count == 0 && !hasErrors)
                {
                    diagnostics.Add(Diagnostic.Create(
                        Diagnostics.GE0006_NoComponentParameters,
                        model.ExecuteLocation ?? model.StructLocation,
                        model.StructName));
                    hasErrors = true;
                }

                // GE0007: no deltaTime (warning).
                if (!hasDeltaTime)
                {
                    diagnostics.Add(Diagnostic.Create(
                        Diagnostics.GE0007_NoDeltaTime,
                        model.ExecuteLocation ?? model.StructLocation,
                        model.StructName));
                }

                // Store validated component params and flags for code gen.
                model.ValidComponentParameters = componentParams;
                model.OptionalComponentParameters = optionalParams;
                model.HasDeltaTime = hasDeltaTime;
                model.HasEntityId = hasEntityId;
                model.HasEntityCommands = hasEntityCommands;
            }

            // GE0016: struct has instance fields (warning).
            if (model.HasInstanceFields)
            {
                diagnostics.Add(Diagnostic.Create(
                    Diagnostics.GE0016_InstanceFields,
                    model.InstanceFieldLocation ?? model.StructLocation,
                    model.StructName));
            }

            // Report all diagnostics.
            foreach (var diag in diagnostics)
            {
                ctx.ReportDiagnostic(diag);
            }

            // Only generate code if there are no errors and we have a valid model.
            if (hasErrors
                || !model.IsPartial
                || model.IsNested
                || model.ExecuteMethodCount != 1
                || model.ValidComponentParameters == null
                || model.ValidComponentParameters.Count == 0)
            {
                return;
            }

            var source = GenerateSource(model);
            var fileName = model.Namespace != null
                ? $"{model.Namespace}.{model.StructName}"
                : model.StructName;
            ctx.AddSource(HintName(fileName), source);
        }

        /// <summary>
        /// Generates the companion partial struct source code.
        /// </summary>
        private static string GenerateSource(EntitySystemModel model)
        {
            var sb = new StringBuilder(2048);
            var components = model.ValidComponentParameters!;
            var optionals = model.OptionalComponentParameters ?? new List<ExecuteParameter>();
            var excluded = model.ExcludedComponents;

            sb.AppendLine("// <auto-generated/>");
            sb.AppendLine("#pragma warning disable CS0162 // Unreachable code");
            sb.AppendLine("#pragma warning disable CS0219 // Variable assigned but never used");
            sb.AppendLine();

            bool hasNamespace = model.Namespace != null;
            if (hasNamespace)
            {
                sb.Append("namespace ");
                sb.AppendLine(model.Namespace);
                sb.AppendLine("{");
            }

            string indent = hasNamespace ? "    " : "";
            string indent2 = indent + "    ";
            string indent3 = indent2 + "    ";
            string indent4 = indent3 + "    ";
            string indent5 = indent4 + "    ";
            string indent6 = indent5 + "    ";

            sb.Append(indent);
            sb.Append("partial struct ");
            sb.AppendLine(model.StructName);
            sb.Append(indent);
            sb.AppendLine("{");

            // Static type ID fields for each required component.
            foreach (var comp in components)
            {
                sb.Append(indent2);
                sb.Append("private static ulong __typeId_");
                sb.Append(MangledName(comp.FullTypeName));
                sb.AppendLine(";");
            }

            // Static type ID fields for each excluded component.
            if (excluded != null)
            {
                foreach (var exc in excluded)
                {
                    sb.Append(indent2);
                    sb.Append("private static ulong __typeId_Excluded_");
                    sb.Append(MangledName(exc.FullName));
                    sb.AppendLine(";");
                }
            }

            // Static type ID fields for each optional component.
            foreach (var opt in optionals)
            {
                string innerName = opt.InnerFullTypeName!;
                sb.Append(indent2);
                sb.Append("private static ulong __typeId_");
                sb.Append(MangledName(innerName));
                sb.AppendLine(";");
            }

            // Cached query handle and type-ID-resolved flag.
            sb.Append(indent2);
            sb.AppendLine("private static ulong __queryHandle;");
            sb.Append(indent2);
            sb.AppendLine("private static bool __typeIdsResolved;");
            sb.AppendLine();

            // __RegisterSystem method — only registers with GameSystemRunner.
            // Type IDs are resolved lazily in __EnsureTypeIds (called from __Execute)
            // because [ModuleInitializer] runs before engine components are registered.
            sb.Append(indent2);
            sb.AppendLine("[global::System.Runtime.CompilerServices.ModuleInitializer]");
            sb.Append(indent2);
            sb.AppendLine("internal static void __RegisterSystem()");
            sb.Append(indent2);
            sb.AppendLine("{");

            sb.AppendLine();
            sb.Append(indent3);
            sb.AppendLine("global::GameEngine.Scripting.Runtime.GameSystemRunner.RegisterEntitySystem(");
            sb.Append(indent4);
            sb.Append("\"");
            sb.Append(model.FullName);
            sb.AppendLine("\",");
            sb.Append(indent4);
            sb.Append(model.Order.ToString());
            sb.AppendLine(",");
            sb.Append(indent4);
            sb.AppendLine("__Execute,");
            sb.Append(indent4);
            sb.Append("__Destroy");

            bool hasRunAfter = model.RunAfter != null && model.RunAfter.Count > 0;
            bool hasRunBefore = model.RunBefore != null && model.RunBefore.Count > 0;

            if (hasRunAfter || hasRunBefore)
            {
                sb.AppendLine(",");
                // runAfter parameter
                sb.Append(indent4);
                if (hasRunAfter)
                {
                    sb.Append("runAfter: new[] { ");
                    for (int ra = 0; ra < model.RunAfter!.Count; ra++)
                    {
                        if (ra > 0) sb.Append(", ");
                        sb.Append("\"");
                        sb.Append(model.RunAfter[ra]);
                        sb.Append("\"");
                    }
                    sb.Append(" }");
                }
                else
                {
                    sb.Append("runAfter: null");
                }

                if (hasRunBefore)
                {
                    sb.AppendLine(",");
                    sb.Append(indent4);
                    sb.Append("runBefore: new[] { ");
                    for (int rb = 0; rb < model.RunBefore!.Count; rb++)
                    {
                        if (rb > 0) sb.Append(", ");
                        sb.Append("\"");
                        sb.Append(model.RunBefore[rb]);
                        sb.Append("\"");
                    }
                    sb.Append(" }");
                }
            }

            if (model.IsSimulation || model.RateKind != 0)
            {
                sb.AppendLine(",");
                sb.Append(indent4);
                sb.Append(model.IsSimulation
                    ? "cadence: global::GameEngine.Scripting.SystemCadence.Simulation"
                    : "cadence: global::GameEngine.Scripting.SystemCadence.Frame");
            }

            if (model.RateKind == 1)
            {
                sb.AppendLine(",");
                sb.Append(indent4);
                sb.Append("rate: global::GameEngine.Scripting.SystemRate.EveryNRuns(");
                sb.Append(model.RateDivisor.ToString(System.Globalization.CultureInfo.InvariantCulture));
                sb.Append("u)");
            }
            else if (model.RateKind == 2)
            {
                sb.AppendLine(",");
                sb.Append(indent4);
                sb.Append("rate: global::GameEngine.Scripting.SystemRate.Hz(");
                sb.Append(model.RateHz.ToString("R", System.Globalization.CultureInfo.InvariantCulture));
                sb.Append(", ");
                sb.Append(model.RateTime == 1
                    ? "global::GameEngine.Scripting.SystemTime.Real, "
                    : "global::GameEngine.Scripting.SystemTime.Gameplay, ");
                sb.Append(model.RateMaxCatchUp.ToString(System.Globalization.CultureInfo.InvariantCulture));
                sb.Append("u)");
            }

            sb.AppendLine(");");

            sb.Append(indent2);
            sb.AppendLine("}");
            sb.AppendLine();

            // __EnsureTypeIds — lazily resolves component type IDs on first Execute call.
            // Deferred because [ModuleInitializer] runs before engine components are registered.
            sb.Append(indent2);
            sb.AppendLine("private static void __EnsureTypeIds()");
            sb.Append(indent2);
            sb.AppendLine("{");
            sb.Append(indent3);
            sb.AppendLine("if (__typeIdsResolved) return;");

            // Register/resolve each required component type.
            foreach (var comp in components)
            {
                sb.Append(indent3);
                sb.Append("__typeId_");
                sb.Append(MangledName(comp.FullTypeName));
                if (comp.BuiltInNativeName != null)
                {
                    sb.Append(" = global::GameEngine.ECS.Ecs.GetComponentTypeIdByName(\"");
                    sb.Append(comp.BuiltInNativeName);
                    sb.AppendLine("\");");
                }
                else
                {
                    sb.Append(" = global::GameEngine.ECS.Ecs.RegisterBlobComponent(");
                    sb.AppendLine();
                    sb.Append(indent4);
                    sb.Append("\"");
                    sb.Append(comp.FullTypeName);
                    sb.Append("\", (uint)global::System.Runtime.CompilerServices.Unsafe.SizeOf<");
                    sb.Append(comp.QualifiedTypeName);
                    sb.AppendLine(">());");
                }
            }

            // Resolve excluded component type IDs.
            if (excluded != null)
            {
                foreach (var exc in excluded)
                {
                    sb.Append(indent3);
                    sb.Append("__typeId_Excluded_");
                    sb.Append(MangledName(exc.FullName));
                    if (exc.BuiltInNativeName != null)
                    {
                        sb.Append(" = global::GameEngine.ECS.Ecs.GetComponentTypeIdByName(\"");
                        sb.Append(exc.BuiltInNativeName);
                        sb.AppendLine("\");");
                    }
                    else
                    {
                        sb.Append(" = global::GameEngine.ECS.Ecs.RegisterBlobComponent(");
                        sb.AppendLine();
                        sb.Append(indent4);
                        sb.Append("\"");
                        sb.Append(exc.FullName);
                        sb.Append("\", (uint)global::System.Runtime.CompilerServices.Unsafe.SizeOf<");
                        sb.Append(exc.QualifiedName);
                        sb.AppendLine(">());");
                    }
                }
            }

            // Resolve optional component type IDs.
            foreach (var opt in optionals)
            {
                string innerName = opt.InnerFullTypeName!;
                sb.Append(indent3);
                sb.Append("__typeId_");
                sb.Append(MangledName(innerName));
                if (opt.InnerBuiltInNativeName != null)
                {
                    sb.Append(" = global::GameEngine.ECS.Ecs.GetComponentTypeIdByName(\"");
                    sb.Append(opt.InnerBuiltInNativeName);
                    sb.AppendLine("\");");
                }
                else
                {
                    sb.Append(" = global::GameEngine.ECS.Ecs.RegisterBlobComponent(");
                    sb.AppendLine();
                    sb.Append(indent4);
                    sb.Append("\"");
                    sb.Append(innerName);
                    sb.Append("\", (uint)global::System.Runtime.CompilerServices.Unsafe.SizeOf<");
                    sb.Append(opt.QualifiedTypeName);
                    sb.AppendLine(">());");
                }
            }

            sb.Append(indent3);
            sb.AppendLine("__typeIdsResolved = true;");
            sb.Append(indent2);
            sb.AppendLine("}");
            sb.AppendLine();

            // __Execute method.
            sb.Append(indent2);
            sb.AppendLine("internal static void __Execute(ulong worldHandle, float deltaTime)");
            sb.Append(indent2);
            sb.AppendLine("{");

            // Lazily resolve type IDs and create query on first call.
            sb.Append(indent3);
            sb.AppendLine("if (__queryHandle == 0)");
            sb.Append(indent3);
            sb.AppendLine("{");
            sb.Append(indent4);
            sb.AppendLine("__EnsureTypeIds();");

            // Required type IDs array.
            sb.Append(indent4);
            sb.Append("global::System.Span<ulong> __req = stackalloc ulong[] { ");
            for (int i = 0; i < components.Count; i++)
            {
                if (i > 0) sb.Append(", ");
                sb.Append("__typeId_");
                sb.Append(MangledName(components[i].FullTypeName));
            }
            sb.AppendLine(" };");

            // Excluded type IDs array.
            if (excluded != null && excluded.Count > 0)
            {
                sb.Append(indent4);
                sb.Append("global::System.Span<ulong> __exc = stackalloc ulong[] { ");
                for (int i = 0; i < excluded.Count; i++)
                {
                    if (i > 0) sb.Append(", ");
                    sb.Append("__typeId_Excluded_");
                    sb.Append(MangledName(excluded[i].FullName));
                }
                sb.AppendLine(" };");

                sb.Append(indent4);
                sb.AppendLine(
                    "__queryHandle = global::GameEngine.ECS.Internal.ChunkQueryNative.CreateCachedQuery(worldHandle, __req, __exc);");
            }
            else
            {
                sb.Append(indent4);
                sb.AppendLine(
                    "__queryHandle = global::GameEngine.ECS.Internal.ChunkQueryNative.CreateCachedQuery(worldHandle, __req, default);");
            }
            if (model.IncludesDisabled)
            {
                sb.Append(indent4);
                sb.AppendLine("global::GameEngine.ECS.Internal.ChunkQueryNative.IncludeDisabled(__queryHandle);");
            }

            sb.Append(indent3);
            sb.AppendLine("}");
            sb.AppendLine();

            // Reset query and iterate.
            sb.Append(indent3);
            sb.AppendLine("global::GameEngine.ECS.Internal.ChunkQueryNative.ResetQuery(__queryHandle, out int __archetypeCount);");
            sb.AppendLine();
            sb.Append(indent3);
            sb.Append("var __instance = default(");
            sb.Append(model.StructName);
            sb.AppendLine(");");

            if (model.HasEntityCommands)
            {
                sb.Append(indent3);
                sb.AppendLine("var __commands = new global::GameEngine.Scripting.EntityCommands(worldHandle);");
            }

            sb.Append(indent3);
            sb.AppendLine("for (int __a = 0; __a < __archetypeCount; __a++)");
            sb.Append(indent3);
            sb.AppendLine("{");

            sb.Append(indent4);
            sb.AppendLine("global::GameEngine.ECS.Internal.ChunkQueryNative.GetArchetypeInfo(__queryHandle, __a,");
            sb.Append(indent5);
            sb.AppendLine("out _, out int __chunkCount);");

            // Per-archetype: check if optional components are present.
            foreach (var opt in optionals)
            {
                string innerName = opt.InnerFullTypeName!;
                string mangledInner = MangledName(innerName);
                sb.AppendLine();
                sb.Append(indent4);
                sb.Append("bool __has_");
                sb.Append(mangledInner);
                sb.Append(" = global::GameEngine.ECS.Internal.ChunkQueryNative.ArchetypeHasComponent(__queryHandle, __a, __typeId_");
                sb.Append(mangledInner);
                sb.AppendLine(");");
            }

            sb.AppendLine();

            // Chunk-cursor iteration: storage is colocated (one ArchetypeTable per
            // archetype, all component columns share the same chunk boundaries), so
            // per-chunk spans are fetched in O(1) by chunk index. This replaced the
            // entity-offset slice walk, whose native lookup re-scanned chunks from 0
            // on every call (O(chunks^2 * components) per archetype).
            sb.Append(indent4);
            sb.AppendLine("for (int __c = 0; __c < __chunkCount; __c++)");
            sb.Append(indent4);
            sb.AppendLine("{");

            // Get spans for each required component.
            foreach (var comp in components)
            {
                string mangledComp = MangledName(comp.FullTypeName);
                sb.Append(indent5);
                if (comp.RefKind == RefKind.Ref)
                {
                    sb.Append("var __span_");
                    sb.Append(mangledComp);
                    sb.Append(" = global::GameEngine.ECS.Internal.ChunkQueryNative.GetChunkSpan<");
                    sb.Append(comp.QualifiedTypeName);
                    sb.AppendLine(">(");
                    sb.Append(indent6);
                    sb.Append("__queryHandle, __a, __c, __typeId_");
                    sb.Append(mangledComp);
                    sb.AppendLine(");");
                }
                else // RefKind.In
                {
                    sb.Append("var __span_");
                    sb.Append(mangledComp);
                    sb.Append(" = global::GameEngine.ECS.Internal.ChunkQueryNative.GetChunkReadOnlySpan<");
                    sb.Append(comp.QualifiedTypeName);
                    sb.AppendLine(">(");
                    sb.Append(indent6);
                    sb.Append("__queryHandle, __a, __c, __typeId_");
                    sb.Append(mangledComp);
                    sb.AppendLine(");");
                }
            }

            // Get conditional read-only spans for optional components.
            foreach (var opt in optionals)
            {
                string innerName = opt.InnerFullTypeName!;
                string mangledInner = MangledName(innerName);
                sb.Append(indent5);
                sb.Append("global::System.ReadOnlySpan<");
                sb.Append(opt.QualifiedTypeName);
                sb.Append("> __span_");
                sb.Append(mangledInner);
                sb.Append(" = __has_");
                sb.Append(mangledInner);
                sb.AppendLine();
                sb.Append(indent6);
                sb.Append("? global::GameEngine.ECS.Internal.ChunkQueryNative.GetChunkReadOnlySpan<");
                sb.Append(opt.QualifiedTypeName);
                sb.Append(">(__queryHandle, __a, __c, __typeId_");
                sb.Append(mangledInner);
                sb.AppendLine(")");
                sb.Append(indent6);
                sb.AppendLine(": default;");
            }

            // Compute entity count: minimum across all present component spans.
            sb.Append(indent5);
            sb.Append("int __count = __span_");
            sb.Append(MangledName(components[0].FullTypeName));
            sb.AppendLine(".Length;");
            for (int i = 1; i < components.Count; i++)
            {
                sb.Append(indent5);
                sb.Append("__count = global::System.Math.Min(__count, __span_");
                sb.Append(MangledName(components[i].FullTypeName));
                sb.AppendLine(".Length);");
            }
            foreach (var opt in optionals)
            {
                string mangledInner = MangledName(opt.InnerFullTypeName!);
                sb.Append(indent5);
                sb.Append("if (__has_");
                sb.Append(mangledInner);
                sb.Append(") __count = global::System.Math.Min(__count, __span_");
                sb.Append(mangledInner);
                sb.AppendLine(".Length);");
            }

            // Trailing chunks can be empty; skip them.
            sb.Append(indent5);
            sb.AppendLine("if (__count == 0) continue;");
            sb.AppendLine();

            // Get the chunk's entities if needed (clamped so __entities[__i] can never overrun).
            if (model.HasEntityId)
            {
                sb.Append(indent5);
                sb.AppendLine(
                    "var __entities = global::GameEngine.ECS.Internal.ChunkQueryNative.GetChunkEntities(__queryHandle, __a, __c);");
                sb.Append(indent5);
                sb.AppendLine("__count = global::System.Math.Min(__count, __entities.Length);");
            }

            // Inner entity loop.
            sb.Append(indent5);
            sb.AppendLine("for (int __i = 0; __i < __count; __i++)");
            sb.Append(indent5);
            sb.AppendLine("{");

            // Construct optional values per entity.
            foreach (var opt in optionals)
            {
                string innerName = opt.InnerFullTypeName!;
                string mangledInner = MangledName(innerName);
                sb.Append(indent6);
                sb.Append("var __opt_");
                sb.Append(mangledInner);
                sb.Append(" = __has_");
                sb.Append(mangledInner);
                sb.AppendLine();
                sb.Append(indent6);
                sb.Append("    ? new global::GameEngine.Scripting.ReadOnlyOptional<");
                sb.Append(opt.QualifiedTypeName);
                sb.Append(">(__span_");
                sb.Append(mangledInner);
                sb.AppendLine("[__i])");
                sb.Append(indent6);
                sb.Append("    : global::GameEngine.Scripting.ReadOnlyOptional<");
                sb.Append(opt.QualifiedTypeName);
                sb.AppendLine(">.None;");
            }

            // Build the Execute call.
            sb.Append(indent6);
            sb.Append("__instance.Execute(");
            sb.AppendLine();

            var allParams = model.Parameters!;
            for (int i = 0; i < allParams.Count; i++)
            {
                var param = allParams[i];
                sb.Append(indent6);
                sb.Append("    ");

                if (param.Role == ParameterRole.DeltaTime)
                {
                    sb.Append("deltaTime");
                }
                else if (param.Role == ParameterRole.EntityId)
                {
                    sb.Append("__entities[__i]");
                }
                else if (param.Role == ParameterRole.Component)
                {
                    string mangledParam = MangledName(param.FullTypeName);
                    if (param.RefKind == RefKind.Ref)
                    {
                        sb.Append("ref __span_");
                        sb.Append(mangledParam);
                        sb.Append("[__i]");
                    }
                    else // RefKind.In
                    {
                        sb.Append("in __span_");
                        sb.Append(mangledParam);
                        sb.Append("[__i]");
                    }
                }
                else if (param.Role == ParameterRole.EntityCommands)
                {
                    sb.Append("__commands");
                }
                else if (param.Role == ParameterRole.OptionalReadOnlyComponent)
                {
                    string mangledInner = MangledName(param.InnerFullTypeName!);
                    sb.Append("__opt_");
                    sb.Append(mangledInner);
                }

                if (i < allParams.Count - 1)
                    sb.Append(",");
                sb.AppendLine();
            }

            sb.Append(indent6);
            sb.AppendLine(");");

            sb.Append(indent5);
            sb.AppendLine("}"); // end entity loop

            sb.Append(indent4);
            sb.AppendLine("}"); // end chunk loop

            sb.Append(indent3);
            sb.AppendLine("}"); // end archetype loop

            sb.Append(indent2);
            sb.AppendLine("}"); // end __Execute
            sb.AppendLine();

            // __Destroy method.
            sb.Append(indent2);
            sb.AppendLine("internal static void __Destroy()");
            sb.Append(indent2);
            sb.AppendLine("{");
            sb.Append(indent3);
            sb.AppendLine("if (__queryHandle != 0)");
            sb.Append(indent3);
            sb.AppendLine("{");
            sb.Append(indent4);
            sb.AppendLine("global::GameEngine.ECS.Internal.ChunkQueryNative.DestroyCachedQuery(__queryHandle);");
            sb.Append(indent4);
            sb.AppendLine("__queryHandle = 0;");
            sb.Append(indent3);
            sb.AppendLine("}");
            sb.Append(indent2);
            sb.AppendLine("}"); // end __Destroy

            sb.Append(indent);
            sb.AppendLine("}"); // end struct

            if (hasNamespace)
            {
                sb.AppendLine("}"); // end namespace
            }

            return sb.ToString();
        }
    }

    // -----------------------------------------------------------------------
    // Data model classes
    // -----------------------------------------------------------------------

    internal sealed class EntitySystemModel : IEquatable<EntitySystemModel>
    {
        public string StructName = "";
        public string? Namespace;
        public string FullName = "";
        public Location? StructLocation;
        public bool IsPartial;
        public bool IsNested;
        public bool HasInstanceFields;
        public Location? InstanceFieldLocation;
        public int Order;
        public int ExecuteMethodCount;
        public Location? ExecuteLocation;
        public bool ExecuteIsStatic;
        public bool ExecuteIsGeneric;
        public bool ExecuteIsAsync;
        public List<ExecuteParameter>? Parameters;
        public List<ComponentTypeInfo>? ExcludedComponents;
        public bool IncludesDisabled;
        public List<string>? RunAfter;
        public List<string>? RunBefore;
        public bool IsSimulation;
        public byte RateKind; // 0 = EveryRun, 1 = EveryNRuns, 2 = Hz
        public uint RateDivisor;
        public double RateHz;
        public byte RateTime; // 0 = Gameplay, 1 = Real
        public uint RateMaxCatchUp;
        public int RateAttributeCount;
        public string? InvalidRateReason;

        // Set after validation.
        public List<ExecuteParameter>? ValidComponentParameters;
        public List<ExecuteParameter>? OptionalComponentParameters;
        public bool HasDeltaTime;
        public bool HasEntityId;
        public bool HasEntityCommands;

        public bool Equals(EntitySystemModel? other)
        {
            if (other is null) return false;
            if (ReferenceEquals(this, other)) return true;
            return StructName == other.StructName
                && Namespace == other.Namespace
                && FullName == other.FullName
                && Equals(StructLocation, other.StructLocation)
                && IsPartial == other.IsPartial
                && IsNested == other.IsNested
                && HasInstanceFields == other.HasInstanceFields
                && Equals(InstanceFieldLocation, other.InstanceFieldLocation)
                && Order == other.Order
                && ExecuteMethodCount == other.ExecuteMethodCount
                && Equals(ExecuteLocation, other.ExecuteLocation)
                && ExecuteIsStatic == other.ExecuteIsStatic
                && ExecuteIsGeneric == other.ExecuteIsGeneric
                && ExecuteIsAsync == other.ExecuteIsAsync
                && HasDeltaTime == other.HasDeltaTime
                && HasEntityId == other.HasEntityId
                && HasEntityCommands == other.HasEntityCommands
                && SequenceEqual(Parameters, other.Parameters)
                && SequenceEqual(ExcludedComponents, other.ExcludedComponents)
                && IncludesDisabled == other.IncludesDisabled
                && StringListEqual(RunAfter, other.RunAfter)
                && StringListEqual(RunBefore, other.RunBefore)
                && IsSimulation == other.IsSimulation
                && RateKind == other.RateKind
                && RateDivisor == other.RateDivisor
                && RateHz.Equals(other.RateHz)
                && RateTime == other.RateTime
                && RateMaxCatchUp == other.RateMaxCatchUp
                && InvalidRateReason == other.InvalidRateReason;
        }

        public override bool Equals(object? obj) => Equals(obj as EntitySystemModel);

        public override int GetHashCode()
        {
            // Hash based on identity-defining fields only.
            int hash = FullName.GetHashCode();
            hash = hash * 31 + Order;
            hash = hash * 31 + ExecuteMethodCount;
            hash = hash * 31 + (Parameters?.Count ?? 0);
            hash = hash * 31 + (HasEntityCommands ? 1 : 0);
            hash = hash * 31 + (RunAfter?.Count ?? 0);
            hash = hash * 31 + (RunBefore?.Count ?? 0);
            hash = hash * 31 + (IsSimulation ? 1 : 0);
            hash = hash * 31 + RateKind;
            hash = hash * 31 + (int)RateDivisor;
            hash = hash * 31 + RateHz.GetHashCode();
            hash = hash * 31 + RateTime;
            hash = hash * 31 + (int)RateMaxCatchUp;
            hash = hash * 31 + (InvalidRateReason?.GetHashCode() ?? 0);
            return hash;
        }

        private static bool SequenceEqual<T>(List<T>? a, List<T>? b) where T : IEquatable<T>
        {
            if (a is null && b is null) return true;
            if (a is null || b is null) return false;
            if (a.Count != b.Count) return false;
            for (int i = 0; i < a.Count; i++)
                if (!a[i].Equals(b[i])) return false;
            return true;
        }

        private static bool StringListEqual(List<string>? a, List<string>? b)
        {
            if (a is null && b is null) return true;
            if (a is null || b is null) return false;
            if (a.Count != b.Count) return false;
            for (int i = 0; i < a.Count; i++)
                if (a[i] != b[i]) return false;
            return true;
        }
    }

    internal sealed class ExecuteParameter : IEquatable<ExecuteParameter>
    {
        public string Name = "";
        public string TypeName = "";
        public string? TypeNamespace;
        public string FullTypeName = "";
        /// <summary>
        /// The component as generated code writes it, with global:: in the type arguments too. For an optional parameter,
        /// this is its inner type.
        /// </summary>
        public string QualifiedTypeName = "";
        public RefKind RefKind;
        public ParameterRole Role;
        public bool ImplementsIComponent;
        public bool IsUnmanaged;
        public bool HasStructLayout;
        /// <summary>A ref of an engine-owned mirror (a readonly struct with [BuiltInComponent]): GE0027.</summary>
        public bool IsEngineOwnedMirror;
        /// <summary>
        /// The first whole-value assignment to a ref of a mirror whose fields the engine keeps in part: GE0028.
        /// </summary>
        public Location? WholeValueAssignment;
        public string? InnerFullTypeName;
        public Location? Location;
        /// <summary>
        /// Non-null if the component type has [BuiltInComponent("...")].
        /// Contains the native C++ name for GetComponentTypeIdByName lookup.
        /// </summary>
        public string? BuiltInNativeName;
        /// <summary>
        /// Non-null for optional parameters whose inner type has [BuiltInComponent].
        /// </summary>
        public string? InnerBuiltInNativeName;

        public bool Equals(ExecuteParameter? other)
        {
            if (other is null) return false;
            return Name == other.Name
                && FullTypeName == other.FullTypeName
                && QualifiedTypeName == other.QualifiedTypeName
                && RefKind == other.RefKind
                && Role == other.Role
                && ImplementsIComponent == other.ImplementsIComponent
                && IsUnmanaged == other.IsUnmanaged
                && HasStructLayout == other.HasStructLayout
                && IsEngineOwnedMirror == other.IsEngineOwnedMirror
                && Equals(WholeValueAssignment, other.WholeValueAssignment)
                && InnerFullTypeName == other.InnerFullTypeName
                && Equals(Location, other.Location)
                && BuiltInNativeName == other.BuiltInNativeName
                && InnerBuiltInNativeName == other.InnerBuiltInNativeName;
        }

        public override bool Equals(object? obj) => Equals(obj as ExecuteParameter);
        public override int GetHashCode() => FullTypeName.GetHashCode();
    }

    internal sealed class ComponentTypeInfo : IEquatable<ComponentTypeInfo>
    {
        public string TypeName = "";
        public string? TypeNamespace;
        public string FullName = "";
        /// <summary>The type as generated code writes it, with global:: in the type arguments too.</summary>
        public string QualifiedName = "";
        public string? BuiltInNativeName;

        public bool Equals(ComponentTypeInfo? other)
        {
            if (other is null) return false;
            return FullName == other.FullName
                && QualifiedName == other.QualifiedName
                && BuiltInNativeName == other.BuiltInNativeName;
        }

        public override bool Equals(object? obj) => Equals(obj as ComponentTypeInfo);
        public override int GetHashCode() => FullName.GetHashCode();
    }

    internal sealed class GameSystemModel : IEquatable<GameSystemModel>
    {
        public string ClassName = "";
        public string? Namespace;
        public string FullName = "";
        public Location? ClassLocation;
        public bool IsPartial;
        public bool IsNested;
        public bool HasPublicParameterlessConstructor;
        public int Order;
        public List<string>? RunAfter;
        public List<string>? RunBefore;

        public bool Equals(GameSystemModel? other)
        {
            if (other is null) return false;
            if (ReferenceEquals(this, other)) return true;
            return ClassName == other.ClassName
                && Namespace == other.Namespace
                && FullName == other.FullName
                && Equals(ClassLocation, other.ClassLocation)
                && IsPartial == other.IsPartial
                && IsNested == other.IsNested
                && HasPublicParameterlessConstructor == other.HasPublicParameterlessConstructor
                && Order == other.Order
                && StringListEqual(RunAfter, other.RunAfter)
                && StringListEqual(RunBefore, other.RunBefore);
        }

        public override bool Equals(object? obj) => Equals(obj as GameSystemModel);

        public override int GetHashCode()
        {
            int hash = FullName.GetHashCode();
            hash = hash * 31 + Order;
            hash = hash * 31 + (RunAfter?.Count ?? 0);
            hash = hash * 31 + (RunBefore?.Count ?? 0);
            return hash;
        }

        private static bool StringListEqual(List<string>? a, List<string>? b)
        {
            if (a is null && b is null) return true;
            if (a is null || b is null) return false;
            if (a.Count != b.Count) return false;
            for (int i = 0; i < a.Count; i++)
                if (a[i] != b[i]) return false;
            return true;
        }
    }

    internal enum ParameterRole
    {
        Component,
        DeltaTime,
        EntityId,
        OptionalReadOnlyComponent,
        EntityCommands,
    }

    // -----------------------------------------------------------------------
    // Diagnostic descriptors
    // -----------------------------------------------------------------------

    internal static class Diagnostics
    {
        private const string Category = "GameEngine.ECS";

        public static readonly DiagnosticDescriptor GE0001_MustBePartialStruct = new(
            id: "GE0001",
            title: "IEntitySystem must be a partial struct",
            messageFormat: "'{0}' implements IEntitySystem but is not declared as 'partial struct'",
            category: Category,
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0002_NoExecuteMethod = new(
            id: "GE0002",
            title: "Execute method not found",
            messageFormat:
                "'{0}' implements IEntitySystem but does not declare an Execute method",
            category: Category,
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0003_NotUnmanaged = new(
            id: "GE0003",
            title: "Component parameter type is not unmanaged",
            messageFormat: "Component type '{0}' is not an unmanaged type",
            category: Category,
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0004_NotIComponent = new(
            id: "GE0004",
            title: "Component parameter type does not implement IComponent",
            messageFormat:
                "Parameter type '{0}' does not implement IComponent. Implement IComponent on '{0}', or use a parameter that Execute also takes: 'float deltaTime', 'float fixedDeltaTime' in a [SimulationSystem], EntityCommands, or an Entity to get the current entity.",
            category: Category,
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0005_MissingStructLayout = new(
            id: "GE0005",
            title: "Component struct missing [StructLayout]",
            messageFormat:
                "Component type '{0}' must have [StructLayout(LayoutKind.Sequential)] to ensure correct C#/C++ memory layout",
            category: Category,
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0006_NoComponentParameters = new(
            id: "GE0006",
            title: "Execute must have at least one required component parameter",
            messageFormat:
                "'{0}'.Execute must have at least one required component parameter (ref T or in T where T : IComponent)",
            category: Category,
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0007_NoDeltaTime = new(
            id: "GE0007",
            title: "No deltaTime parameter",
            messageFormat:
                "'{0}'.Execute has no 'float deltaTime' parameter (unusual for a per-frame system)",
            category: Category,
            defaultSeverity: DiagnosticSeverity.Warning,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0008_MultipleExecuteMethods = new(
            id: "GE0008",
            title: "Multiple Execute methods found",
            messageFormat:
                "'{0}' declares multiple Execute methods; IEntitySystem requires exactly one",
            category: Category,
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0009_ExecuteMustNotBeGeneric = new(
            id: "GE0009",
            title: "Execute must not be generic",
            messageFormat: "'{0}'.Execute must not be a generic method",
            category: Category,
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0010_ExecuteMustNotBeStatic = new(
            id: "GE0010",
            title: "Execute must not be static",
            messageFormat: "'{0}'.Execute must be an instance method, not static",
            category: Category,
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0011_ExecuteMustNotBeAsync = new(
            id: "GE0011",
            title: "Execute must not be async",
            messageFormat: "'{0}'.Execute must not be async",
            category: Category,
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0012_ComponentByValue = new(
            id: "GE0012",
            title: "Component parameter passed by value",
            messageFormat:
                "Parameter '{0}' of type '{1}' is passed by value; use 'ref' for read-write or 'in' for read-only access",
            category: Category,
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0013_MustNotBeNested = new(
            id: "GE0013",
            title: "IEntitySystem must not be a nested type",
            messageFormat: "'{0}' implements IEntitySystem but is a nested type",
            category: Category,
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);


        public static readonly DiagnosticDescriptor GE0015_DuplicateComponent = new(
            id: "GE0015",
            title: "Duplicate component type in Execute parameters",
            messageFormat:
                "Component type '{0}' appears multiple times in Execute parameters",
            category: Category,
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0016_InstanceFields = new(
            id: "GE0016",
            title: "IEntitySystem struct declares instance fields",
            messageFormat:
                "'{0}' declares instance fields which will be zero-initialized each frame; consider using static fields instead",
            category: Category,
            defaultSeverity: DiagnosticSeverity.Warning,
            isEnabledByDefault: true);

        // GE0017/GE0019 are CODEGEN constraints, not runtime ones: the generated
        // registration is a `partial class` at file scope, so a non-partial or nested
        // subclass simply cannot receive one. Such a system still runs — GameSystemRunner's
        // reflection discovery finds it and stamps its ALC — but a discovered entry is
        // built with null runAfter/runBefore, so [After]/[Before] are silently dropped.
        // Warning, therefore, not error: erroring would fail the build for a shape the
        // runtime fully supports. GE0018 stays an error because neither path can construct
        // the type at all.
        public static readonly DiagnosticDescriptor GE0017_GameSystemMustBePartialClass = new(
            id: "GE0017",
            title: "GameSystem subclass is not registered at startup (not partial)",
            messageFormat:
                "'{0}' extends GameSystem but is not declared 'partial', so no registration is generated: "
                + "it is found by reflection discovery instead and its [After]/[Before] attributes are ignored. "
                + "Declare it 'partial class' to register it.",
            category: Category,
            defaultSeverity: DiagnosticSeverity.Warning,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0018_GameSystemNoParameterlessConstructor = new(
            id: "GE0018",
            title: "GameSystem subclass must have a public parameterless constructor",
            messageFormat:
                "'{0}' extends GameSystem but does not have a public parameterless constructor",
            category: Category,
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0019_GameSystemMustNotBeNested = new(
            id: "GE0019",
            title: "GameSystem subclass is not registered at startup (nested type)",
            messageFormat:
                "'{0}' extends GameSystem but is declared inside another type, so no registration is generated: "
                + "it is found by reflection discovery instead and its [After]/[Before] attributes are ignored. "
                + "Move it to file scope to register it.",
            category: Category,
            defaultSeverity: DiagnosticSeverity.Warning,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0020_OptionalNotIComponent = new(
            id: "GE0020",
            title: "ReadOnlyOptional inner type does not implement IComponent",
            messageFormat:
                "ReadOnlyOptional inner type '{0}' does not implement IComponent",
            category: Category,
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0021_DuplicateRequiredOptional = new(
            id: "GE0021",
            title: "Component type appears as both required and optional",
            messageFormat:
                "Component type '{0}' appears as both a required and optional parameter",
            category: Category,
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0022_OptionalByRef = new(
            id: "GE0022",
            title: "ReadOnlyOptional must not be passed by ref or in",
            messageFormat:
                "ReadOnlyOptional<{0}> must be passed by value, not by ref or in",
            category: Category,
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0023_EntityCommandsByRef = new(
            id: "GE0023",
            title: "EntityCommands must not be passed by ref or in",
            messageFormat:
                "EntityCommands must be passed by value, not by ref or in",
            category: Category,
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0024_MultipleEntityCommands = new(
            id: "GE0024",
            title: "Multiple EntityCommands parameters",
            messageFormat:
                "'{0}'.Execute has multiple EntityCommands parameters; only one is allowed",
            category: Category,
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0025_ComponentFieldSkipped = new(
            id: "GE0025",
            title: "Component field excluded from the exported schema",
            messageFormat:
                "Component '{0}' field '{1}' of type '{2}' has no schema mapping and is excluded "
                + "from the inspector, scene serialization, and hot-reload migration (its bytes "
                + "still exist but read as an opaque region)",
            category: Category,
            defaultSeverity: DiagnosticSeverity.Warning,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0026_ComponentSchemaUnavailable = new(
            id: "GE0026",
            title: "Component has no exportable field schema",
            messageFormat:
                "Component '{0}' has no exportable field schema (generic, not unmanaged, or "
                + "LayoutKind.Auto); it will not appear with editable fields in the inspector "
                + "and will not persist to .scene files",
            category: Category,
            defaultSeverity: DiagnosticSeverity.Warning,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0027_RefOfEngineOwnedComponent = new(
            id: "GE0027",
            title: "A ref of a component the engine owns",
            messageFormat:
                "Parameter '{0}' takes '{1}' by ref, but the engine owns {1} and a script only reads it; take it as 'in'",
            category: Category,
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0028_WholeValueWriteOfEngineFields = new(
            id: "GE0028",
            title: "A whole-value write of a component with fields the engine keeps",
            messageFormat:
                "'{0} = ...' writes every byte of '{1}', including the fields the engine keeps (hidden, read-only "
                + "and runtime fields); set the fields you change",
            category: Category,
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0029_AiNameWithoutMethod = new(
            id: "GE0029",
            title: "An AI name class without its method",
            messageFormat:
                "'{0}' has [{1}] but no '{2}'; add the method, or the AI does not get the name",
            category: "GameEngine.AI",
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0030_AiNameNotReachable = new(
            id: "GE0030",
            title: "An AI name class that the generated code cannot reach",
            messageFormat:
                "'{0}' has [{1}] but it or a class around it is private or protected; make it public or internal",
            category: "GameEngine.AI",
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0031_AiNameEmpty = new(
            id: "GE0031",
            title: "An AI name class with an empty name",
            messageFormat: "'{0}' has [{1}] with an empty name; give the name that a program file uses",
            category: "GameEngine.AI",
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0032_AiNameGenericClass = new(
            id: "GE0032",
            title: "An AI name class that is generic",
            messageFormat:
                "'{0}' has [{1}] but it or a class around it is generic, so the generated code cannot name it; "
                + "make it a class that is not generic",
            category: "GameEngine.AI",
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0033_AiNameFileClash = new(
            id: "GE0033",
            title: "Two AI name classes with one generated file name",
            messageFormat:
                "'{0}' and '{2}' have [{1}] and give one generated file name; rename one of the two classes",
            category: "GameEngine.AI",
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0034_AiNameTwice = new(
            id: "GE0034",
            title: "Two classes with one AI name",
            messageFormat:
                "'{0}' and '{2}' both have [{1}(\"{3}\")]; give each class a name of its own, or the engine refuses "
                + "the second when the scripts load",
            category: "GameEngine.AI",
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0035_AiTaskMemoryTypes = new(
            id: "GE0035",
            title: "An AI task whose methods name different memory types",
            messageFormat:
                "'{0}' has [{1}] but its methods name the memory types '{2}'; give Enter, Tick and Exit the same "
                + "memory struct, or no memory parameter",
            category: "GameEngine.AI",
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0036_AiTaskMemoryNotValues = new(
            id: "GE0036",
            title: "An AI task memory that holds more than values",
            messageFormat:
                "'{0}' has [{1}] but its memory '{2}' is not a struct of value fields; the engine keeps the memory "
                + "as numbers, so give it only numbers, bools, enums, fixed buffers and structs of them, and no "
                + "pointer",
            category: "GameEngine.AI",
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0037_AiTaskMemoryHoldsEntity = new(
            id: "GE0037",
            title: "An AI task memory that holds an Entity",
            messageFormat:
                "'{0}' has [{1}] but its memory '{2}' holds an Entity; a game save keeps the memory as numbers, and "
                + "after a load the number does not name the entity, so keep the entity in a component of the game",
            category: "GameEngine.AI",
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0038_AiTaskMemoryTooLarge = new(
            id: "GE0038",
            title: "An AI task memory over 252 bytes",
            messageFormat:
                "'{0}' has [{1}] but its memory '{2}; the engine keeps 252 bytes for the memory of a task, so make "
                + "the struct smaller",
            category: "GameEngine.AI",
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0039_AiCommandDataNotValues = new(
            id: "GE0039",
            title: "An AI command data that holds more than values",
            messageFormat:
                "'{0}' has [{1}] but its data '{2}' is not a struct of value fields; the engine copies the data as "
                + "bytes, so give it only numbers, bools, enums, fixed buffers, entities and structs of them, and no "
                + "pointer",
            category: "GameEngine.AI",
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0040_AiCommandDataTooLarge = new(
            id: "GE0040",
            title: "An AI command data over 64 bytes",
            messageFormat:
                "'{0}' has [{1}] but its data '{2}; an order holds 64 bytes at most, so make the struct smaller, or "
                + "keep the rest in a component and give its entity",
            category: "GameEngine.AI",
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0041_AiArgumentType = new(
            id: "GE0041",
            title: "An AI argument of a type that an argument does not take",
            messageFormat:
                "'{0}' has [{1}] but the field {2}; an argument is a float, a uint, a System.Numerics.Vector3, an "
                + "AssetGuid or an Entity, so use one of them",
            category: "GameEngine.AI",
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0042_AiArgumentWithoutAttribute = new(
            id: "GE0042",
            title: "AI arguments with no field, or with a field without [AiArgument]",
            messageFormat: "'{0}' has [{1}] but {2}",
            category: "GameEngine.AI",
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0043_AiArgumentDefault = new(
            id: "GE0043",
            title: "An AI argument default of another type",
            messageFormat:
                "'{0}' has [{1}] but the default of its argument '{2}; give a default of the type of the field, or no "
                + "default",
            category: "GameEngine.AI",
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0044_AiArgumentEntityDefault = new(
            id: "GE0044",
            title: "An Entity AI argument with a default",
            messageFormat:
                "'{0}' has [{1}] but the argument '{2}' is an Entity and has a default; remove the default, because "
                + "each agent gives the entity of a parameter of the program",
            category: "GameEngine.AI",
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0045_AiArgumentName = new(
            id: "GE0045",
            title: "AI arguments with an empty or a repeated name",
            messageFormat: "'{0}' has [{1}] but {2}; give each argument a name of its own",
            category: "GameEngine.AI",
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0046_AiArgumentsTypes = new(
            id: "GE0046",
            title: "AI task methods that name different arguments",
            messageFormat:
                "'{0}' has [{1}] but its methods name the arguments '{2}'; name one struct in each method that takes "
                + "arguments",
            category: "GameEngine.AI",
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0047_AiArgumentsTooLarge = new(
            id: "GE0047",
            title: "AI arguments over 64 bytes",
            messageFormat:
                "'{0}' has [{1}] but its arguments '{2}; the arguments of a task or a condition take 64 bytes at most, "
                + "so use fewer arguments",
            category: "GameEngine.AI",
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0048_AiArgumentsLayout = new(
            id: "GE0048",
            title: "AI arguments with a layout of their own",
            messageFormat:
                "'{0}' has [{1}] but its arguments {2}, because the engine writes the fields in their order",
            category: "GameEngine.AI",
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);

        public static readonly DiagnosticDescriptor GE0051_InvalidUpdateRate = new(
            id: "GE0051",
            title: "Invalid system update rate attribute",
            messageFormat:
                "Entity system '{0}' has an invalid update rate: {1}",
            category: Category,
            defaultSeverity: DiagnosticSeverity.Error,
            isEnabledByDefault: true);
    }
}
