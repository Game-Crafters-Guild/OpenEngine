#nullable enable

using System;
using System.Collections.Generic;
using System.Collections.Immutable;
using System.Globalization;
using System.Text;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.CSharp;

namespace GameEngine.SourceGenerators
{
    /// <summary>
    /// Pipeline 4 of the EntitySystemGenerator: each class with [AiInput], [AiCondition], [AiTask], [AiEvent] or
    /// [AiCommand] gets a [ModuleInitializer] that registers its name in the engine's AI registry through
    /// GameEngine.Scripting.AiScriptNames when the assembly loads. An input's batch calls the class's
    /// <c>static float Read(Entity)</c> for each AI entity of the batch, a condition's its <c>static bool Test(Entity)</c>,
    /// a task's batches its <c>Enter</c>, <c>Tick</c> and <c>Exit</c>, and a command's batch its <c>Apply</c> for each
    /// order whose AI entity is alive: one call into managed code for a batch, none for an entity. An entity whose method
    /// throws gets 0, false or a failed task; an order whose Apply throws is dropped. A condition or a task whose
    /// methods take an arguments struct registers the [AiArgument] fields of the struct, and its batches give each call
    /// its struct.
    /// </summary>
    internal static class AiNamesPipeline
    {
        private const string AiInputAttributeFqn = "GameEngine.Scripting.AiInputAttribute";
        private const string AiConditionAttributeFqn = "GameEngine.Scripting.AiConditionAttribute";
        private const string AiTaskAttributeFqn = "GameEngine.Scripting.AiTaskAttribute";
        private const string AiEventAttributeFqn = "GameEngine.Scripting.AiEventAttribute";
        private const string AiCommandAttributeFqn = "GameEngine.Scripting.AiCommandAttribute";
        private const string EntityFqn = "GameEngine.Entity";
        private const string AiTaskStatusFqn = "GameEngine.Scripting.AiTaskStatus";
        private const string AiTaskContextFqn = "GameEngine.Scripting.AiTaskContext";
        private const string AiTaskExitReasonFqn = "GameEngine.Scripting.AiTaskExitReason";
        private const string AiArgumentAttributeFqn = "GameEngine.Scripting.AiArgumentAttribute";
        private const string AssetGuidFqn = "GameEngine.Scripting.AssetGuid";
        private const string Vector3Fqn = "System.Numerics.Vector3";
        private const string InlineArrayAttributeFqn = "System.Runtime.CompilerServices.InlineArrayAttribute";
        private const string ArgumentTypeFqn = "global::GameEngine.Scripting.AiArgumentType";
        // The engine keeps 64 cells of 4 bytes for a task, one of them for the result of its last tick.
        private const int MaxTaskMemoryBytes = 252;
        // The engine keeps 64 bytes for the data of one order.
        private const int MaxCommandDataBytes = 64;
        // The engine copies the arguments struct of a condition or a task for each call, so it is small.
        private const int MaxArgumentBytes = 64;

        private enum NameKind
        {
            Input,
            Condition,
            Task,
            Event,
            Command,
        }

        // One attributed class: what the registration needs, or the diagnostic that replaces it.
        private sealed class AiNameModel : IEquatable<AiNameModel>
        {
            public NameKind Kind;
            public string TypeName = "";
            public string MetadataName = "";
            public string Name = "";
            public string Caption = "";
            public string Unit = "";
            // A task: the fully qualified memory struct, empty for a task with no memory, and its optional methods.
            public string MemoryType = "";
            public bool HasEnter;
            public bool HasExit;
            // A command: the fully qualified data struct of its Apply, empty for a command with no data.
            public string DataType = "";
            // A condition or a task: the fully qualified arguments struct, empty for none; the generated types and
            // attributes of its fields; and which methods of a task take it (the Test of a condition always does).
            public string ArgumentsType = "";
            public string ArgumentTypes = "";
            public string ArgumentEntries = "";
            public bool EnterTakesArguments;
            public bool TickTakesArguments;
            public bool ExitTakesArguments;
            public DiagnosticDescriptor? Error;
            public string ErrorMethod = "";
            public Location? Location;

            public bool Equals(AiNameModel? other)
            {
                if (other is null) return false;
                if (ReferenceEquals(this, other)) return true;
                return Kind == other.Kind
                    && TypeName == other.TypeName
                    && MetadataName == other.MetadataName
                    && Name == other.Name
                    && Caption == other.Caption
                    && Unit == other.Unit
                    && MemoryType == other.MemoryType
                    && HasEnter == other.HasEnter
                    && HasExit == other.HasExit
                    && DataType == other.DataType
                    && ArgumentsType == other.ArgumentsType
                    && ArgumentTypes == other.ArgumentTypes
                    && ArgumentEntries == other.ArgumentEntries
                    && EnterTakesArguments == other.EnterTakesArguments
                    && TickTakesArguments == other.TickTakesArguments
                    && ExitTakesArguments == other.ExitTakesArguments
                    && ReferenceEquals(Error, other.Error)
                    && ErrorMethod == other.ErrorMethod
                    && Equals(Location, other.Location);
            }

            public override bool Equals(object? candidate) => candidate is AiNameModel other && Equals(other);

            public override int GetHashCode()
            {
                unchecked
                {
                    int hash = (int)Kind;
                    hash = hash * 31 + TypeName.GetHashCode();
                    hash = hash * 31 + Name.GetHashCode();
                    return hash * 31 + (Error?.Id.GetHashCode() ?? 0);
                }
            }
        }

        public static void Register(IncrementalGeneratorInitializationContext context)
        {
            Add(context, AiInputAttributeFqn, NameKind.Input);
            Add(context, AiConditionAttributeFqn, NameKind.Condition);
            Add(context, AiTaskAttributeFqn, NameKind.Task);
            Add(context, AiEventAttributeFqn, NameKind.Event);
            Add(context, AiCommandAttributeFqn, NameKind.Command);
        }

        // One pipeline for each kind: every class of the kind is emitted together, so two classes that clash are found.
        private static void Add(IncrementalGeneratorInitializationContext context, string attribute, NameKind kind)
        {
            var models = context.SyntaxProvider.ForAttributeWithMetadataName(
                attribute,
                predicate: static (node, _) => node is Microsoft.CodeAnalysis.CSharp.Syntax.ClassDeclarationSyntax,
                transform: (attributeContext, cancellation) => Extract(attributeContext, kind));
            context.RegisterSourceOutput(models.Collect(), EmitKind);
        }

        private static AiNameModel Extract(GeneratorAttributeSyntaxContext attributeContext, NameKind kind)
        {
            var type = (INamedTypeSymbol)attributeContext.TargetSymbol;
            AttributeData attribute = attributeContext.Attributes[0];
            var model = new AiNameModel
            {
                Kind = kind,
                TypeName = type.ToDisplayString(SymbolDisplayFormat.FullyQualifiedFormat),
                MetadataName = type.ToDisplayString(),
                Location = type.Locations.Length > 0 ? type.Locations[0] : null,
            };
            if (attribute.ConstructorArguments.Length > 0 && attribute.ConstructorArguments[0].Value is string name)
                model.Name = name;
            foreach (var argument in attribute.NamedArguments)
            {
                if (argument.Key == "Caption" && argument.Value.Value is string caption)
                    model.Caption = caption;
                else if (argument.Key == "Unit" && argument.Value.Value is string unit)
                    model.Unit = unit;
            }

            if (string.IsNullOrEmpty(model.Name))
                model.Error = Diagnostics.GE0031_AiNameEmpty;
            else if (IsGeneric(type))
                model.Error = Diagnostics.GE0032_AiNameGenericClass;
            else if (!IsReachable(type))
                model.Error = Diagnostics.GE0030_AiNameNotReachable;
            else if (kind == NameKind.Input && !HasMethod(type, "Read", SpecialType.System_Single))
            {
                model.Error = Diagnostics.GE0029_AiNameWithoutMethod;
                model.ErrorMethod = "public static float Read(Entity agent)";
            }
            else if (kind == NameKind.Condition)
            {
                ExtractCondition(type, model);
            }
            else if (kind == NameKind.Task)
            {
                ExtractTask(type, model);
            }
            else if (kind == NameKind.Command)
            {
                ExtractCommand(type, model);
            }
            return model;
        }

        // The Test of a condition class and its arguments struct, or the error that names what is wrong and the fix.
        private static void ExtractCondition(INamedTypeSymbol type, AiNameModel model)
        {
            if (!FindTest(type, out ITypeSymbol? arguments))
            {
                model.Error = Diagnostics.GE0029_AiNameWithoutMethod;
                model.ErrorMethod = "public static bool Test(Entity agent)";
                return;
            }
            if (arguments != null)
                ExtractArguments(arguments, model);
        }

        // Finds `public static bool Test(Entity agent)` or `Test(Entity agent, in TArguments arguments)`, public or
        // internal; `arguments` is TArguments, or null for the form with no arguments.
        private static bool FindTest(INamedTypeSymbol type, out ITypeSymbol? arguments)
        {
            arguments = null;
            foreach (ISymbol member in type.GetMembers("Test"))
            {
                if (member is not IMethodSymbol method || !method.IsStatic || method.IsGenericMethod ||
                    method.ReturnType.SpecialType != SpecialType.System_Boolean ||
                    (method.DeclaredAccessibility != Accessibility.Public &&
                     method.DeclaredAccessibility != Accessibility.Internal))
                    continue;
                ImmutableArray<IParameterSymbol> parameters = method.Parameters;
                if (parameters.Length is < 1 or > 2 || parameters[0].RefKind != RefKind.None ||
                    !IsEntity(parameters[0].Type))
                    continue;
                if (parameters.Length == 2 && !IsArgumentsParameter(parameters[1]))
                    continue;
                arguments = parameters.Length == 2 ? parameters[1].Type : null;
                return true;
            }
            return false;
        }

        // True for the last parameter of a method that reads its arguments: `in TArguments`, a struct.
        private static bool IsArgumentsParameter(IParameterSymbol parameter) =>
            parameter.RefKind == RefKind.In && parameter.Type.TypeKind == TypeKind.Struct;

        // Fills the argument list of `model` from the fields of the arguments struct `arguments`, or sets the error
        // that names what is wrong and the fix. The engine writes each field at the sum of the sizes in front of it.
        private static void ExtractArguments(ITypeSymbol arguments, AiNameModel model)
        {
            string structName = arguments.ToDisplayString();
            model.ArgumentsType = arguments.ToDisplayString(SymbolDisplayFormat.FullyQualifiedFormat);
            string? layout = HasLayoutAttribute(arguments) ? "StructLayout"
                : FindAttribute(arguments, InlineArrayAttributeFqn) != null ? "InlineArray"
                : null;
            if (layout != null)
            {
                model.Error = Diagnostics.GE0048_AiArgumentsLayout;
                model.ErrorMethod = "'" + structName + "' has a layout of its own; remove [" + layout + "]";
                return;
            }
            var types = new List<string>();
            var entries = new List<string>();
            var names = new HashSet<string>(StringComparer.Ordinal);
            int bytes = 0;
            foreach (ISymbol member in arguments.GetMembers())
            {
                if (member is not IFieldSymbol { IsStatic: false } field)
                    continue;
                string fieldText = "'" + (field.AssociatedSymbol?.Name ?? field.Name) + "' of its arguments '" +
                                   structName + "'";
                AttributeData? attribute = FindAttribute(field, AiArgumentAttributeFqn);
                if (attribute == null)
                {
                    model.Error = Diagnostics.GE0042_AiArgumentWithoutAttribute;
                    model.ErrorMethod = "the field " + fieldText + " has no [AiArgument]; give each field " +
                                        "[AiArgument(\"name\")] with the name that a program file writes";
                    return;
                }
                if (ArgumentTypeOf(field.Type) is not var (typeName, size))
                {
                    model.Error = Diagnostics.GE0041_AiArgumentType;
                    model.ErrorMethod = fieldText + " is a '" + field.Type.ToDisplayString() + "'";
                    return;
                }
                string name = attribute.ConstructorArguments.Length > 0 &&
                              attribute.ConstructorArguments[0].Value is string given ? given : "";
                if (name.Length == 0 || !names.Add(name))
                {
                    model.Error = Diagnostics.GE0045_AiArgumentName;
                    model.ErrorMethod = name.Length == 0
                        ? "the field " + fieldText + " has an empty name"
                        : "two fields of its arguments '" + structName + "' have the name '" + name + "'";
                    return;
                }
                string? entry = ArgumentEntry(attribute, typeName, name, model);
                if (entry == null)
                    return;
                bytes += size;
                types.Add(ArgumentTypeFqn + "." + typeName);
                entries.Add(entry);
            }
            if (types.Count == 0)
            {
                model.Error = Diagnostics.GE0042_AiArgumentWithoutAttribute;
                model.ErrorMethod = "its arguments '" + structName + "' has no field; give it one field with " +
                                    "[AiArgument(\"name\")], or remove its 'in' parameter from the methods";
                return;
            }
            if (bytes > MaxArgumentBytes)
            {
                model.Error = Diagnostics.GE0047_AiArgumentsTooLarge;
                model.ErrorMethod = structName + "' is " + bytes + " bytes";
                return;
            }
            model.ArgumentTypes = string.Join(", ", types);
            model.ArgumentEntries = string.Join(", ", entries);
        }

        // The attribute of the class `attributeName` on `symbol`, or null.
        private static AttributeData? FindAttribute(ISymbol symbol, string attributeName)
        {
            foreach (AttributeData attribute in symbol.GetAttributes())
            {
                if (attribute.AttributeClass?.ToDisplayString() == attributeName)
                    return attribute;
            }
            return null;
        }

        // The AiArgumentType name and the size in bytes of a field of `type`; null for a type that is not an argument.
        private static (string Name, int Size)? ArgumentTypeOf(ITypeSymbol type)
        {
            if (type.SpecialType == SpecialType.System_Single)
                return ("Number", 4);
            if (type.SpecialType == SpecialType.System_UInt32)
                return ("WholeNumber", 4);
            return type.ToDisplayString() switch
            {
                Vector3Fqn => ("Vector3", 12),
                AssetGuidFqn => ("Asset", 16),
                EntityFqn => ("Entity", 8),
                _ => null,
            };
        }

        // The generated AiArgumentAttribute of one argument, with its default as a constant of its type; null, with the
        // error in `model`, for a default that the type does not take.
        private static string? ArgumentEntry(AttributeData attribute, string typeName, string name, AiNameModel model)
        {
            var properties = new List<string>();
            foreach (var argument in attribute.NamedArguments)
            {
                if (argument.Key == "Caption" && argument.Value.Value is string caption)
                    properties.Add("Caption = " + SymbolDisplay.FormatLiteral(caption, quote: true));
                else if (argument.Key == "Unit" && argument.Value.Value is string unit)
                    properties.Add("Unit = " + SymbolDisplay.FormatLiteral(unit, quote: true));
                else if (argument.Key == "Default" && !argument.Value.IsNull)
                {
                    if (typeName == "Entity")
                    {
                        model.Error = Diagnostics.GE0044_AiArgumentEntityDefault;
                        model.ErrorMethod = name;
                        return null;
                    }
                    string? defaultText = DefaultText(argument.Value, typeName);
                    if (defaultText == null)
                    {
                        model.Error = Diagnostics.GE0043_AiArgumentDefault;
                        model.ErrorMethod = name + "' is not " + DefaultWords(typeName);
                        return null;
                    }
                    properties.Add("Default = " + defaultText);
                }
            }
            string entry = "new global::GameEngine.Scripting.AiArgumentAttribute(" +
                           SymbolDisplay.FormatLiteral(name, quote: true) + ")";
            return properties.Count == 0 ? entry : entry + " { " + string.Join(", ", properties) + " }";
        }

        // The default as a constant that the registration reads, or null when the value does not fit the type: a float
        // for a Number, a uint for a WholeNumber, three floats for a Vector3, the text of a GUID for an Asset.
        private static string? DefaultText(TypedConstant value, string typeName)
        {
            switch (typeName)
            {
                case "Number":
                    return NumberOf(value) is float single ? FloatText(single) : null;
                case "WholeNumber":
                    return WholeNumberOf(value) is uint whole
                        ? whole.ToString(CultureInfo.InvariantCulture) + "u"
                        : null;
                case "Vector3":
                    if (value.Kind != TypedConstantKind.Array || value.Values.Length != 3)
                        return null;
                    var components = new List<string>();
                    foreach (TypedConstant component in value.Values)
                    {
                        if (NumberOf(component) is not float coordinate)
                            return null;
                        components.Add(FloatText(coordinate));
                    }
                    return "new float[] { " + string.Join(", ", components) + " }";
                case "Asset":
                    return value.Value is string text && Guid.TryParse(text, out _)
                        ? SymbolDisplay.FormatLiteral(text, quote: true)
                        : null;
                default:
                    return null;
            }
        }

        // A finite number as a float, from a constant of a number type; null for another value.
        private static float? NumberOf(TypedConstant value)
        {
            if (value.Kind != TypedConstantKind.Primitive || value.Value is null or string or bool or char)
                return null;
            float number = (float)Convert.ToDouble(value.Value, CultureInfo.InvariantCulture);
            return float.IsNaN(number) || float.IsInfinity(number) ? null : number;
        }

        // A whole number of 0 or more that a uint holds, from a constant of a whole number type; null for another
        // value.
        private static uint? WholeNumberOf(TypedConstant value)
        {
            if (value.Kind != TypedConstantKind.Primitive)
                return null;
            switch (value.Value)
            {
                case uint whole:
                    return whole;
                case int or long or short or sbyte or byte or ushort or ulong:
                    decimal number = Convert.ToDecimal(value.Value, CultureInfo.InvariantCulture);
                    return number is >= 0 and <= uint.MaxValue ? (uint)number : null;
                default:
                    return null;
            }
        }

        private static string FloatText(float number) => number.ToString("R", CultureInfo.InvariantCulture) + "f";

        // The words of a default of an argument type in an error.
        private static string DefaultWords(string typeName) => typeName switch
        {
            "Number" => "a number",
            "WholeNumber" => "a whole number of 0 or more",
            "Vector3" => "an array of three numbers",
            _ => "the text of a GUID",
        };

        // The Apply of a command class and its data struct, or the error that names what is wrong and the fix.
        private static void ExtractCommand(INamedTypeSymbol type, AiNameModel model)
        {
            if (!FindApply(type, out ITypeSymbol? data))
            {
                model.Error = Diagnostics.GE0029_AiNameWithoutMethod;
                model.ErrorMethod = "public static void Apply(Entity agent, in TData data)";
                return;
            }
            if (data == null)
                return;
            model.DataType = data.ToDisplayString(SymbolDisplayFormat.FullyQualifiedFormat);
            if (data.TypeKind != TypeKind.Struct || !data.IsUnmanagedType || HoldsField(data, IsPointer, 0))
            {
                model.Error = Diagnostics.GE0039_AiCommandDataNotValues;
                model.ErrorMethod = data.ToDisplayString();
            }
            else if (SizeOf(data, 0) is int size && size > MaxCommandDataBytes)
            {
                model.Error = Diagnostics.GE0040_AiCommandDataTooLarge;
                model.ErrorMethod = data.ToDisplayString() + "' is " + size + " bytes";
            }
        }

        // Finds `public static void Apply(Entity agent, in TData data)` or `Apply(Entity agent)`, public or internal;
        // `data` is TData, or null for the form with no data.
        private static bool FindApply(INamedTypeSymbol type, out ITypeSymbol? data)
        {
            data = null;
            foreach (ISymbol member in type.GetMembers("Apply"))
            {
                if (member is not IMethodSymbol method || !method.IsStatic || method.IsGenericMethod ||
                    !method.ReturnsVoid || (method.DeclaredAccessibility != Accessibility.Public &&
                                            method.DeclaredAccessibility != Accessibility.Internal))
                    continue;
                ImmutableArray<IParameterSymbol> parameters = method.Parameters;
                if (parameters.Length is < 1 or > 2 || parameters[0].RefKind != RefKind.None ||
                    !IsEntity(parameters[0].Type))
                    continue;
                if (parameters.Length == 2 && parameters[1].RefKind != RefKind.In)
                    continue;
                data = parameters.Length == 2 ? parameters[1].Type : null;
                return true;
            }
            return false;
        }

        // The methods of a task class and its memory struct, or the error that names what is wrong and the fix.
        private static void ExtractTask(INamedTypeSymbol type, AiNameModel model)
        {
            var memories = new List<ITypeSymbol?>();
            var arguments = new List<ITypeSymbol>();
            if (!FindTaskMethod(type, "Tick", AiTaskStatusFqn, false, memories, arguments, out _,
                                out model.TickTakesArguments))
            {
                model.Error = Diagnostics.GE0029_AiNameWithoutMethod;
                model.ErrorMethod = "public static AiTaskStatus Tick(ref TMemory memory, in AiTaskContext context)";
                return;
            }
            if (!FindTaskMethod(type, "Enter", null, false, memories, arguments, out model.HasEnter,
                                out model.EnterTakesArguments))
            {
                model.Error = Diagnostics.GE0029_AiNameWithoutMethod;
                model.ErrorMethod = "public static void Enter(ref TMemory memory, in AiTaskContext context)";
                return;
            }
            if (!FindTaskMethod(type, "Exit", null, true, memories, arguments, out model.HasExit,
                                out model.ExitTakesArguments))
            {
                model.Error = Diagnostics.GE0029_AiNameWithoutMethod;
                model.ErrorMethod =
                    "public static void Exit(ref TMemory memory, in AiTaskContext context, AiTaskExitReason reason)";
                return;
            }
            ITypeSymbol? memory = memories[0];
            foreach (ITypeSymbol? other in memories)
            {
                if (!SymbolEqualityComparer.Default.Equals(memory, other))
                {
                    model.Error = Diagnostics.GE0035_AiTaskMemoryTypes;
                    model.ErrorMethod = (memory?.ToDisplayString() ?? "no memory") + "' and '" +
                                        (other?.ToDisplayString() ?? "no memory");
                    return;
                }
            }
            foreach (ITypeSymbol other in arguments)
            {
                if (!SymbolEqualityComparer.Default.Equals(arguments[0], other))
                {
                    model.Error = Diagnostics.GE0046_AiArgumentsTypes;
                    model.ErrorMethod = arguments[0].ToDisplayString() + "' and '" + other.ToDisplayString();
                    return;
                }
            }
            if (memory != null && !CheckTaskMemory(memory, model))
                return;
            if (arguments.Count > 0)
                ExtractArguments(arguments[0], model);
        }

        // Sets the memory struct of a task; false, with the error that names what is wrong and the fix.
        private static bool CheckTaskMemory(ITypeSymbol memory, AiNameModel model)
        {
            model.MemoryType = memory.ToDisplayString(SymbolDisplayFormat.FullyQualifiedFormat);
            if (memory.TypeKind != TypeKind.Struct || !memory.IsUnmanagedType || HoldsField(memory, IsPointer, 0))
            {
                model.Error = Diagnostics.GE0036_AiTaskMemoryNotValues;
                model.ErrorMethod = memory.ToDisplayString();
            }
            else if (HoldsField(memory, IsEntity, 0))
            {
                model.Error = Diagnostics.GE0037_AiTaskMemoryHoldsEntity;
                model.ErrorMethod = memory.ToDisplayString();
            }
            else if (SizeOf(memory, 0) is int size && size > MaxTaskMemoryBytes)
            {
                model.Error = Diagnostics.GE0038_AiTaskMemoryTooLarge;
                model.ErrorMethod = memory.ToDisplayString() + "' takes " + size + " bytes";
            }
            return model.Error == null;
        }

        // Finds the static method `name` of a task class: a public or internal method that returns `returns` (void when
        // null) and takes the memory by ref or nothing, the context by in, for an Exit the reason, and the arguments
        // by in or nothing. Adds its memory type (null for none) to `memories` and its arguments type to `arguments`.
        // False when the class has a member of the name but no such method.
        private static bool FindTaskMethod(INamedTypeSymbol type, string name, string? returns, bool takesReason,
                                           List<ITypeSymbol?> memories, List<ITypeSymbol> arguments, out bool found,
                                           out bool takesArguments)
        {
            found = false;
            takesArguments = false;
            ImmutableArray<ISymbol> members = type.GetMembers(name);
            foreach (ISymbol member in members)
            {
                if (member is not IMethodSymbol method || !method.IsStatic || method.IsGenericMethod ||
                    (method.DeclaredAccessibility != Accessibility.Public &&
                     method.DeclaredAccessibility != Accessibility.Internal))
                    continue;
                bool returnsMatch = returns == null ? method.ReturnsVoid
                                                    : method.ReturnType.ToDisplayString() == returns;
                if (!returnsMatch || !MatchTaskParameters(method.Parameters, takesReason, out ITypeSymbol? memory,
                                                          out ITypeSymbol? argument))
                    continue;
                memories.Add(memory);
                if (argument != null)
                    arguments.Add(argument);
                takesArguments = argument != null;
                found = true;
                return true;
            }
            return members.IsEmpty && returns == null;
        }

        // True when `parameters` are, in order: the memory by ref or none, the context by in, the reason when
        // `takesReason`, and the arguments by in or none; `memory` and `argument` are their types, null for none.
        private static bool MatchTaskParameters(ImmutableArray<IParameterSymbol> parameters, bool takesReason,
                                                out ITypeSymbol? memory, out ITypeSymbol? argument)
        {
            memory = null;
            argument = null;
            int index = 0;
            if (index < parameters.Length && parameters[index].RefKind == RefKind.Ref)
                memory = parameters[index++].Type;
            if (index >= parameters.Length || parameters[index].RefKind != RefKind.In ||
                parameters[index].Type.ToDisplayString() != AiTaskContextFqn)
                return false;
            index++;
            if (takesReason)
            {
                if (index >= parameters.Length || parameters[index].RefKind != RefKind.None ||
                    parameters[index].Type.ToDisplayString() != AiTaskExitReasonFqn)
                    return false;
                index++;
            }
            if (index < parameters.Length && IsArgumentsParameter(parameters[index]))
                argument = parameters[index++].Type;
            return index == parameters.Length;
        }

        // True when the type, or a struct in its fields, passes `test`. The walk does not go into a type that passes
        // or into a fixed buffer, which is values; `depth` stops a field cycle.
        private static bool HoldsField(ITypeSymbol type, Func<ITypeSymbol, bool> test, int depth)
        {
            if (test(type))
                return true;
            if (type.TypeKind != TypeKind.Struct || depth > 8)
                return false;
            foreach (ISymbol member in type.GetMembers())
            {
                if (member is IFieldSymbol { IsStatic: false, IsFixedSizeBuffer: false } field &&
                    HoldsField(field.Type, test, depth + 1))
                    return true;
            }
            return false;
        }

        // A pointer, a function pointer, or a number of the size of a pointer (nint, nuint, IntPtr, UIntPtr): none of
        // them names the same thing after a load. Decided by the kind and the special type, so the answer does not
        // depend on the fields that an assembly shows of IntPtr.
        private static bool IsPointer(ITypeSymbol type) =>
            type.TypeKind is TypeKind.Pointer or TypeKind.FunctionPointer ||
            type.SpecialType is SpecialType.System_IntPtr or SpecialType.System_UIntPtr;

        private static bool IsEntity(ITypeSymbol type) => type.ToDisplayString() == EntityFqn;

        // The size in bytes of an unmanaged struct with sequential layout, as the runtime lays it out; null for a
        // layout that the generator does not compute (an explicit size or offsets, or a field cycle).
        private static int? SizeOf(ITypeSymbol type, int depth)
        {
            int? primitive = PrimitiveSize(type);
            if (primitive != null)
                return primitive;
            if (type.TypeKind == TypeKind.Enum && type is INamedTypeSymbol { EnumUnderlyingType: { } underlying })
                return PrimitiveSize(underlying);
            if (type.TypeKind != TypeKind.Struct || depth > 8 || HasLayoutAttribute(type))
                return null;
            int offset = 0;
            int alignment = 1;
            foreach (ISymbol member in type.GetMembers())
            {
                if (member is not IFieldSymbol { IsStatic: false } field)
                    continue;
                int? fieldSize = field.IsFixedSizeBuffer && field.Type is IPointerTypeSymbol pointer
                    ? PrimitiveSize(pointer.PointedAtType) * field.FixedSize
                    : SizeOf(field.Type, depth + 1);
                int? fieldAlignment = field.IsFixedSizeBuffer && field.Type is IPointerTypeSymbol element
                    ? PrimitiveSize(element.PointedAtType)
                    : AlignmentOf(field.Type, depth + 1);
                if (fieldSize == null || fieldAlignment == null)
                    return null;
                offset = (offset + fieldAlignment.Value - 1) / fieldAlignment.Value * fieldAlignment.Value;
                offset += fieldSize.Value;
                alignment = Math.Max(alignment, fieldAlignment.Value);
            }
            return Math.Max(1, (offset + alignment - 1) / alignment * alignment);
        }

        private static int? AlignmentOf(ITypeSymbol type, int depth)
        {
            int? primitive = PrimitiveSize(type);
            if (primitive != null)
                return primitive;
            if (type.TypeKind == TypeKind.Enum && type is INamedTypeSymbol { EnumUnderlyingType: { } underlying })
                return PrimitiveSize(underlying);
            if (type.TypeKind != TypeKind.Struct || depth > 8)
                return null;
            int alignment = 1;
            foreach (ISymbol member in type.GetMembers())
            {
                if (member is not IFieldSymbol { IsStatic: false } field)
                    continue;
                int? fieldAlignment = field.IsFixedSizeBuffer && field.Type is IPointerTypeSymbol pointer
                    ? PrimitiveSize(pointer.PointedAtType)
                    : AlignmentOf(field.Type, depth + 1);
                if (fieldAlignment == null)
                    return null;
                alignment = Math.Max(alignment, fieldAlignment.Value);
            }
            return alignment;
        }

        // The size of a number, a bool or a char. A pointer and a pointer-size number never reach it: IsPointer refuses
        // them first.
        private static int? PrimitiveSize(ITypeSymbol type)
        {
            return type.SpecialType switch
            {
                SpecialType.System_Boolean or SpecialType.System_Byte or SpecialType.System_SByte => 1,
                SpecialType.System_Char or SpecialType.System_Int16 or SpecialType.System_UInt16 => 2,
                SpecialType.System_Int32 or SpecialType.System_UInt32 or SpecialType.System_Single => 4,
                SpecialType.System_Int64 or SpecialType.System_UInt64 or SpecialType.System_Double => 8,
                SpecialType.System_Decimal => 16,
                _ => null,
            };
        }

        // True when the type has a StructLayout attribute, of any kind, also Sequential.
        private static bool HasLayoutAttribute(ITypeSymbol type)
        {
            foreach (AttributeData attribute in type.GetAttributes())
            {
                if (attribute.AttributeClass?.ToDisplayString() == "System.Runtime.InteropServices.StructLayoutAttribute")
                    return true;
            }
            return false;
        }

        // True when the type or a type around it has type parameters.
        private static bool IsGeneric(INamedTypeSymbol type)
        {
            for (INamedTypeSymbol? level = type; level != null; level = level.ContainingType)
            {
                if (level.TypeParameters.Length > 0)
                    return true;
            }
            return false;
        }

        // True when the type and each type around it are public or internal.
        private static bool IsReachable(INamedTypeSymbol type)
        {
            for (INamedTypeSymbol? level = type; level != null; level = level.ContainingType)
            {
                if (level.DeclaredAccessibility != Accessibility.Public &&
                    level.DeclaredAccessibility != Accessibility.Internal)
                    return false;
            }
            return true;
        }

        // True when the type declares a public or internal static method `name` that takes one Entity by value and
        // returns `returns`.
        private static bool HasMethod(INamedTypeSymbol type, string name, SpecialType returns)
        {
            foreach (ISymbol member in type.GetMembers(name))
            {
                if (member is IMethodSymbol method && method.IsStatic && !method.IsGenericMethod &&
                    (method.DeclaredAccessibility == Accessibility.Public ||
                     method.DeclaredAccessibility == Accessibility.Internal) &&
                    method.ReturnType.SpecialType == returns && method.Parameters.Length == 1 &&
                    method.Parameters[0].RefKind == RefKind.None &&
                    method.Parameters[0].Type.ToDisplayString() == EntityFqn)
                    return true;
            }
            return false;
        }

        private static string AttributeName(NameKind kind) => kind switch
        {
            NameKind.Input => "AiInput",
            NameKind.Condition => "AiCondition",
            NameKind.Task => "AiTask",
            NameKind.Command => "AiCommand",
            _ => "AiEvent",
        };

        // Emits each class of one kind; a class whose name or generated file name an earlier class took gets an error.
        private static void EmitKind(SourceProductionContext spc, ImmutableArray<AiNameModel> models)
        {
            var namesTaken = new Dictionary<string, string>(StringComparer.Ordinal);
            var filesTaken = new Dictionary<string, string>(StringComparer.Ordinal);
            foreach (AiNameModel model in models)
            {
                if (model.Error != null)
                {
                    spc.ReportDiagnostic(Diagnostic.Create(model.Error, model.Location, model.MetadataName,
                        AttributeName(model.Kind), model.ErrorMethod));
                    continue;
                }
                string file = SafeName(model.MetadataName) + "_" + AttributeName(model.Kind);
                if (namesTaken.TryGetValue(model.Name, out string? nameHolder))
                {
                    spc.ReportDiagnostic(Diagnostic.Create(Diagnostics.GE0034_AiNameTwice, model.Location,
                        model.MetadataName, AttributeName(model.Kind), nameHolder, model.Name));
                    continue;
                }
                if (filesTaken.TryGetValue(file, out string? fileHolder))
                {
                    spc.ReportDiagnostic(Diagnostic.Create(Diagnostics.GE0033_AiNameFileClash, model.Location,
                        model.MetadataName, AttributeName(model.Kind), fileHolder));
                    continue;
                }
                namesTaken.Add(model.Name, model.MetadataName);
                filesTaken.Add(file, model.MetadataName);
                spc.AddSource(EntitySystemGenerator.HintName(file), Emit(model, file));
            }
        }

        private static string Emit(AiNameModel model, string className)
        {
            string literalName = SymbolDisplay.FormatLiteral(model.Name, quote: true);
            var sb = new StringBuilder();
            sb.AppendLine("// <auto-generated/>");
            sb.AppendLine("#nullable enable");
            sb.AppendLine("#pragma warning disable CA2255");
            sb.AppendLine("namespace GameEngine.Generated.AiNames");
            sb.AppendLine("{");
            sb.AppendLine("    internal static class " + className);
            sb.AppendLine("    {");
            sb.AppendLine("        [global::System.Runtime.CompilerServices.ModuleInitializer]");
            sb.AppendLine("        internal static void Register()");
            sb.AppendLine("        {");
            switch (model.Kind)
            {
                case NameKind.Input:
                    sb.AppendLine("            global::GameEngine.Scripting.AiScriptNames.RegisterInput(typeof(" +
                                  model.TypeName + "), " + literalName + ", " +
                                  SymbolDisplay.FormatLiteral(model.Caption, quote: true) + ", " +
                                  SymbolDisplay.FormatLiteral(model.Unit, quote: true) + ",");
                    AppendBatch(sb, model, "agents, values", "values", "Read", "", "0f", "input", literalName);
                    break;
                case NameKind.Condition:
                    sb.AppendLine("            global::GameEngine.Scripting.AiScriptNames.RegisterCondition(typeof(" +
                                  model.TypeName + "), " + literalName + ",");
                    AppendArgumentList(sb, model);
                    AppendBatch(sb, model, "agents, arguments, argumentStride, holds", "holds", "Test",
                                ConditionArgument(model), "false", "condition", literalName);
                    break;
                case NameKind.Task:
                    AppendTask(sb, model, literalName);
                    break;
                case NameKind.Command:
                    AppendCommand(sb, model, literalName);
                    break;
                default:
                    sb.AppendLine("            global::GameEngine.Scripting.AiScriptNames.RegisterEvent(typeof(" +
                                  model.TypeName + "), " + literalName + ");");
                    break;
            }
            sb.AppendLine("        }");
            sb.AppendLine("    }");
            sb.AppendLine("}");
            return sb.ToString();
        }

        // The line of the argument list of a condition or a task: the types, the attributes and the size of its struct.
        private static void AppendArgumentList(StringBuilder sb, AiNameModel model)
        {
            const string attribute = "global::GameEngine.Scripting.AiArgumentAttribute";
            string types = model.ArgumentTypes.Length == 0
                ? "global::System.Array.Empty<" + ArgumentTypeFqn + ">()"
                : "new " + ArgumentTypeFqn + "[] { " + model.ArgumentTypes + " }";
            string entries = model.ArgumentEntries.Length == 0
                ? "global::System.Array.Empty<" + attribute + ">()"
                : "new " + attribute + "[] { " + model.ArgumentEntries + " }";
            string size = model.ArgumentsType.Length == 0
                ? "0"
                : "global::System.Runtime.CompilerServices.Unsafe.SizeOf<" + model.ArgumentsType + ">()";
            sb.AppendLine("                " + types + ",");
            sb.AppendLine("                " + entries + ",");
            sb.AppendLine("                " + size + ",");
        }

        // The argument of a condition's Test after the entity: the struct of the agent at `index`, or none.
        private static string ConditionArgument(AiNameModel model) =>
            model.ArgumentsType.Length == 0
                ? ""
                : ", in global::System.Runtime.InteropServices.MemoryMarshal.AsRef<" + model.ArgumentsType +
                  ">(arguments.Slice(index * argumentStride))";

        // The batch: the method for each entity, with `arguments` after the entity; an entity whose method throws gets
        // `safeValue`, and the name's report.
        private static void AppendBatch(StringBuilder sb, AiNameModel model, string parameters, string output,
                                        string method, string arguments, string safeValue, string kind,
                                        string literalName)
        {
            sb.AppendLine("                static (" + parameters + ") =>");
            sb.AppendLine("                {");
            sb.AppendLine("                    for (int index = 0; index < agents.Length; index++)");
            sb.AppendLine("                    {");
            sb.AppendLine("                        try");
            sb.AppendLine("                        {");
            sb.AppendLine("                            " + output + "[index] = " + model.TypeName + "." + method +
                          "(agents[index]" + arguments + ");");
            sb.AppendLine("                        }");
            sb.AppendLine("                        catch (global::System.Exception exception)");
            sb.AppendLine("                        {");
            sb.AppendLine("                            " + output + "[index] = " + safeValue + ";");
            sb.AppendLine("                            global::GameEngine.Scripting.AiScriptNames.ReportException(typeof(" +
                          model.TypeName + "), \"" + kind + "\", " + literalName + ", exception);");
            sb.AppendLine("                        }");
            sb.AppendLine("                    }");
            sb.AppendLine("                });");
        }

        // The registration of a task: the size of its memory struct and a batch for each method that the class has.
        private static void AppendTask(StringBuilder sb, AiNameModel model, string literalName)
        {
            string size = model.MemoryType.Length == 0
                ? "0"
                : "global::System.Runtime.CompilerServices.Unsafe.SizeOf<" + model.MemoryType + ">()";
            sb.AppendLine("            global::GameEngine.Scripting.AiScriptNames.RegisterTask(typeof(" + model.TypeName +
                          "), " + literalName + ", " + size + ",");
            AppendArgumentList(sb, model);
            AppendTaskBatch(sb, model, model.HasEnter ? "Enter" : null, model.EnterTakesArguments, literalName, ",");
            AppendTaskBatch(sb, model, "Tick", model.TickTakesArguments, literalName, ",");
            AppendTaskBatch(sb, model, model.HasExit ? "Exit" : null, model.ExitTakesArguments, literalName, ");");
        }

        // The batch of one method of a task, or null when the class does not have it: the method for each call, with
        // the struct of the call's row when it takes the arguments; a call whose Enter or Tick throws fails its task,
        // and the method's report.
        private static void AppendTaskBatch(StringBuilder sb, AiNameModel model, string? method, bool takesArguments,
                                            string literalName, string end)
        {
            if (method == null)
            {
                sb.AppendLine("                null" + end);
                return;
            }
            string memory = model.MemoryType.Length == 0 ? "" : "ref calls.Memory<" + model.MemoryType + ">(index), ";
            string arguments = takesArguments ? ", in calls.Arguments<" + model.ArgumentsType + ">(index)" : "";
            string call = model.TypeName + "." + method + "(" + memory + "calls.Context(index)" +
                          (method == "Exit" ? ", calls.Reason(index)" : "") + arguments + ")";
            sb.AppendLine("                static calls =>");
            sb.AppendLine("                {");
            sb.AppendLine("                    for (int index = 0; index < calls.Count; index++)");
            sb.AppendLine("                    {");
            sb.AppendLine("                        try");
            sb.AppendLine("                        {");
            sb.AppendLine("                            " + (method == "Tick" ? "calls.SetResult(index, " + call + ");"
                                                                             : call + ";"));
            sb.AppendLine("                        }");
            sb.AppendLine("                        catch (global::System.Exception exception)");
            sb.AppendLine("                        {");
            if (method != "Exit")
                sb.AppendLine("                            calls.SetResult(index, " +
                              "global::GameEngine.Scripting.AiTaskStatus.Failed);");
            sb.AppendLine("                            global::GameEngine.Scripting.AiScriptNames.ReportTaskException(" +
                          "typeof(" + model.TypeName + "), " + literalName + ", \"" + method + "\", exception);");
            sb.AppendLine("                        }");
            sb.AppendLine("                    }");
            sb.AppendLine("                }" + end);
        }

        // The registration of a command: the type and the size of its data, and the batch of its Apply. The batch tests
        // the AI entity of each order with the liveness call of the script interface: an order of an entity that is gone
        // gets no Apply. An order whose Apply throws is dropped, with the method's report.
        private static void AppendCommand(StringBuilder sb, AiNameModel model, string literalName)
        {
            bool hasData = model.DataType.Length > 0;
            string type = hasData ? "typeof(" + model.DataType + ")" : "null";
            string size = hasData
                ? "global::System.Runtime.CompilerServices.Unsafe.SizeOf<" + model.DataType + ">()"
                : "0";
            string data = hasData ? ", in calls.Data<" + model.DataType + ">(index)" : "";
            sb.AppendLine("            global::GameEngine.Scripting.AiScriptNames.RegisterCommand(typeof(" +
                          model.TypeName + "), " + literalName + ", " + type + ", " + size + ",");
            sb.AppendLine("                static calls =>");
            sb.AppendLine("                {");
            sb.AppendLine("                    for (int index = 0; index < calls.Count; index++)");
            sb.AppendLine("                    {");
            sb.AppendLine("                        if (!calls.IsAgentAlive(index))");
            sb.AppendLine("                            continue;");
            sb.AppendLine("                        try");
            sb.AppendLine("                        {");
            sb.AppendLine("                            " + model.TypeName + ".Apply(calls.Agent(index)" + data + ");");
            sb.AppendLine("                        }");
            sb.AppendLine("                        catch (global::System.Exception exception)");
            sb.AppendLine("                        {");
            sb.AppendLine("                            global::GameEngine.Scripting.AiScriptNames.ReportCommandException(" +
                          "typeof(" + model.TypeName + "), " + literalName + ", exception);");
            sb.AppendLine("                        }");
            sb.AppendLine("                    }");
            sb.AppendLine("                });");
        }

        // The class name of the registration: the metadata name with each character that a name cannot hold as '_'.
        private static string SafeName(string metadataName)
        {
            var sb = new StringBuilder("AiName_");
            foreach (char c in metadataName)
                sb.Append(char.IsLetterOrDigit(c) ? c : '_');
            return sb.ToString();
        }
    }
}
