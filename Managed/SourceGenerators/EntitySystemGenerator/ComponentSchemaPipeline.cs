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
    /// <summary>
    /// Pipeline 3 of the EntitySystemGenerator: exports a field schema for every
    /// IComponent struct in the compilation into one per-assembly registration hub.
    ///
    /// The hub's [ModuleInitializer] calls Ecs.RegisterComponentSchema(name, size,
    /// fields) at assembly load, which registers the component AND its reflected
    /// field table in the native ComponentFieldRegistry — the same registry native
    /// components fill via GE_REGISTER_COMPONENT. Scene save/load, the inspector,
    /// and hot-reload layout migration then treat C# components exactly like
    /// native ones.
    ///
    /// Offset contract: the hub reads each offset and the size from the CLR when it registers, so they describe
    /// the MANAGED layout that chunk spans and Set/GetComponentBytes touch, not the marshalled one (4-byte bool).
    /// The compiler does not show the layout of every struct, so the generator computes no offset.
    /// </summary>
    internal static class ComponentSchemaPipeline
    {
        private const string IComponentFqn = "GameEngine.Scripting.IComponent";
        private const string BuiltInComponentAttributeFqn = "GameEngine.Scripting.BuiltInComponentAttribute";
        private const string StructLayoutAttributeFqn = "System.Runtime.InteropServices.StructLayoutAttribute";
        private const int kLayoutKindAuto = 3; // LayoutKind.Auto

        // ---------------------------------------------------------------
        // Extraction
        // ---------------------------------------------------------------

        public static bool IsComponentCandidate(SyntaxNode node, CancellationToken ct)
        {
            return node is StructDeclarationSyntax sds
                && sds.BaseList != null
                && sds.BaseList.Types.Count > 0;
        }

        public static ComponentSchemaModel? ExtractComponentModel(
            GeneratorSyntaxContext ctx, CancellationToken ct)
        {
            var structSyntax = (StructDeclarationSyntax)ctx.Node;
            if (ctx.SemanticModel.GetDeclaredSymbol(structSyntax, ct) is not INamedTypeSymbol symbol)
                return null;

            var componentInterface = ctx.SemanticModel.Compilation.GetTypeByMetadataName(IComponentFqn);
            if (componentInterface == null)
                return null;

            bool isComponent = symbol.AllInterfaces.Any(
                i => SymbolEqualityComparer.Default.Equals(i, componentInterface));
            if (!isComponent)
                return null;

            // Built-in components resolve to native reflection by native name; the native
            // side owns their field tables. Generic components cannot be registered.
            foreach (var attr in symbol.GetAttributes())
            {
                if (attr.AttributeClass?.ToDisplayString() == BuiltInComponentAttributeFqn)
                    return null;
            }

            var model = new ComponentSchemaModel
            {
                FullName = symbol.ToDisplayString(),
                Location = structSyntax.Identifier.GetLocation(),
            };

            if (symbol.TypeParameters.Length > 0 || !symbol.IsUnmanagedType)
            {
                model.SchemaUnavailable = true; // GE0026 — registered name+size only (if at all)
                return model;
            }

            if (HasAutoLayout(symbol))
            {
                model.SchemaUnavailable = true; // GE0026: a component has a declared field order
                return model;
            }

            CollectFields(symbol, model);
            return model;
        }

        // ---------------------------------------------------------------
        // Schema fields
        // ---------------------------------------------------------------

        private static bool HasAutoLayout(INamedTypeSymbol symbol)
        {
            foreach (var attr in symbol.GetAttributes())
            {
                if (attr.AttributeClass?.ToDisplayString() != StructLayoutAttributeFqn
                    || attr.ConstructorArguments.Length == 0)
                    continue;
                var v = attr.ConstructorArguments[0].Value;
                int layoutValue = v is short s ? s : v is int i ? i : 0;
                return layoutValue == kLayoutKindAuto;
            }
            return false;
        }

        // How a scene and the inspector see a field of one C# type.
        private readonly struct SchemaType
        {
            public readonly uint Size;
            public readonly ushort FieldType; // ComponentFieldType value; 0 = not schema-representable
            public readonly ushort AssetCategory; // the AssetType an AssetGuid field names; 0 = any

            public SchemaType(uint size, ushort fieldType, ushort assetCategory = 0)
            {
                Size = size;
                FieldType = fieldType;
                AssetCategory = assetCategory;
            }

            public static readonly SchemaType None = default;
        }

        // ComponentFieldType values (mirror of the native ECS FieldTypeId taxonomy).
        private const ushort kBool = 1, kInt8 = 2, kInt16 = 3, kInt32 = 4, kInt64 = 5;
        private const ushort kUInt8 = 6, kUInt16 = 7, kUInt32 = 8, kUInt64 = 9;
        private const ushort kFloat = 10, kDouble = 11;
        private const ushort kVec2 = 12, kVec3 = 13, kVec4 = 14, kQuat = 15, kColor = 17, kRenderLayerMask = 22;
        private const ushort kWorldPosition = 23;
        private const ushort kAssetGuid = 18, kEntityHandle = 19;

        // The engine's AssetType::Prefab, which ECSABI.h names GE_ECS_ASSET_CATEGORY_PREFAB.
        private const ushort kAssetCategoryPrefab = 42;

        private static SchemaType SchemaTypeOf(ITypeSymbol type)
        {
            if (type.TypeKind == TypeKind.Enum && type is INamedTypeSymbol enumType)
            {
                var underlying = enumType.EnumUnderlyingType;
                return underlying != null ? SchemaTypeOf(underlying) : SchemaType.None;
            }

            switch (type.SpecialType)
            {
                case SpecialType.System_Boolean: return new SchemaType(1, kBool);
                case SpecialType.System_SByte:   return new SchemaType(1, kInt8);
                case SpecialType.System_Byte:    return new SchemaType(1, kUInt8);
                case SpecialType.System_Int16:   return new SchemaType(2, kInt16);
                case SpecialType.System_UInt16:  return new SchemaType(2, kUInt16);
                case SpecialType.System_Char:    return new SchemaType(2, kUInt16); // UTF-16 code unit
                case SpecialType.System_Int32:   return new SchemaType(4, kInt32);
                case SpecialType.System_UInt32:  return new SchemaType(4, kUInt32);
                case SpecialType.System_Int64:   return new SchemaType(8, kInt64);
                case SpecialType.System_UInt64:  return new SchemaType(8, kUInt64);
                case SpecialType.System_Single:  return new SchemaType(4, kFloat);
                case SpecialType.System_Double:  return new SchemaType(8, kDouble);
            }

            return type.ToDisplayString() switch
            {
                "GameEngine.Entity" => new SchemaType(8, kEntityHandle),
                "System.Numerics.Vector2" => new SchemaType(8, kVec2),
                "System.Numerics.Vector3" => new SchemaType(12, kVec3),
                "System.Numerics.Vector4" => new SchemaType(16, kVec4),
                "System.Numerics.Quaternion" => new SchemaType(16, kQuat),
                "GameEngine.Scripting.RenderLayerMask" => new SchemaType(4, kRenderLayerMask),
                "GameEngine.Scripting.WorldPosition" => new SchemaType(24, kWorldPosition),
                "GameEngine.Scripting.PrefabRef" => new SchemaType(16, kAssetGuid, kAssetCategoryPrefab),
                _ => SchemaType.None,
            };
        }

        // Fills model.Fields with the PUBLIC plain fields of `symbol` that have a schema type. A public field of
        // another type goes to model.SkippedFields (GE0025), so nothing is skipped silently. Non-public fields
        // and property backing fields are not editable or persisted state.
        private static void CollectFields(INamedTypeSymbol symbol, ComponentSchemaModel model)
        {
            foreach (var member in symbol.GetMembers())
            {
                if (member is not IFieldSymbol field || field.IsStatic || field.IsConst)
                    continue;
                bool isBackingField = field.IsImplicitlyDeclared || field.AssociatedSymbol != null;
                if (field.DeclaredAccessibility != Accessibility.Public || isBackingField)
                    continue;

                var schemaType = field.IsFixedSizeBuffer ? SchemaType.None : SchemaTypeOf(field.Type);
                if (schemaType.FieldType == 0)
                {
                    model.SkippedFields.Add(new SkippedFieldModel
                    {
                        FieldName = field.Name,
                        FieldTypeName = field.IsFixedSizeBuffer
                            ? "fixed " + ((field.Type as IPointerTypeSymbol)?.PointedAtType.ToDisplayString() ?? "?") + "[" + field.FixedSize + "]"
                            : field.Type.ToDisplayString(),
                    });
                    continue;
                }

                model.Fields.Add(new ComponentFieldModel
                {
                    Name = field.Name,
                    Size = schemaType.Size,
                    FieldType = schemaType.FieldType,
                    AssetCategory = schemaType.AssetCategory,
                });
            }
        }

        // ---------------------------------------------------------------
        // Emission
        // ---------------------------------------------------------------

        public static void EmitComponentSchemas(
            SourceProductionContext ctx, ImmutableArray<ComponentSchemaModel?> models)
        {
            // Dedupe (partial structs contribute one model per declaration).
            var unique = new Dictionary<string, ComponentSchemaModel>();
            foreach (var model in models)
            {
                if (model != null && !unique.ContainsKey(model.FullName))
                    unique.Add(model.FullName, model);
            }
            if (unique.Count == 0)
                return;

            var components = unique.Values.OrderBy(m => m.FullName, StringComparer.Ordinal).ToList();

            foreach (var model in components)
            {
                if (model.SchemaUnavailable)
                {
                    ctx.ReportDiagnostic(Diagnostic.Create(
                        Diagnostics.GE0026_ComponentSchemaUnavailable, model.Location, model.FullName));
                    continue;
                }
                foreach (var skipped in model.SkippedFields)
                {
                    ctx.ReportDiagnostic(Diagnostic.Create(
                        Diagnostics.GE0025_ComponentFieldSkipped, model.Location,
                        model.FullName, skipped.FieldName, skipped.FieldTypeName));
                }
            }

            var emittable = components.Where(m => !m.SchemaUnavailable).ToList();
            if (emittable.Count == 0)
                return;

            ctx.AddSource("__ComponentSchemas.g.cs", GenerateHubSource(emittable));
        }

        private static string GenerateHubSource(List<ComponentSchemaModel> components)
        {
            var sb = new StringBuilder(2048);
            sb.AppendLine("// <auto-generated/>");
            sb.AppendLine("// Per-assembly component schema registration hub. Runs once per assembly");
            sb.AppendLine("// load (including every hot-reload domain swap), so the native engine's");
            sb.AppendLine("// ComponentFieldRegistry always describes the layout that the runtime gives");
            sb.AppendLine("// this assembly's components; a changed layout migrates placed instances at registration.");
            sb.AppendLine("#pragma warning disable // the hub names every field, also a volatile or an [Experimental] one");
            sb.AppendLine();
            sb.AppendLine("namespace GameEngine.Generated");
            sb.AppendLine("{");
            sb.AppendLine("    // Obsolete, so the compiler lets it name a component field that is marked [Obsolete].");
            sb.AppendLine("    [global::System.Obsolete]");
            sb.AppendLine("    internal static class __ComponentSchemaRegistration");
            sb.AppendLine("    {");
            sb.AppendLine("        [global::System.Runtime.CompilerServices.ModuleInitializer]");
            sb.AppendLine("        internal static void __RegisterComponentSchemas()");
            sb.AppendLine("        {");
            for (int index = 0; index < components.Count; ++index)
                sb.Append("            __Register").Append(index).AppendLine("();");
            sb.AppendLine("        }");

            // A method for each component: one method would hold a value of every component on the stack.
            for (int index = 0; index < components.Count; ++index)
                AppendRegistration(sb, components[index], index);

            sb.AppendLine();
            sb.AppendLine("        // The byte offset of `field` from the first byte of its component, in the CLR's managed layout.");
            sb.AppendLine("        private static uint __OffsetOf<TField>(ref byte component, in TField field)");
            sb.AppendLine("            => (uint)global::System.Runtime.CompilerServices.Unsafe.ByteOffset(ref component,");
            sb.AppendLine("                ref global::System.Runtime.CompilerServices.Unsafe.As<TField, byte>(");
            sb.AppendLine("                    ref global::System.Runtime.CompilerServices.Unsafe.AsRef(in field)));");
            sb.AppendLine("    }");
            sb.AppendLine("}");
            return sb.ToString();
        }

        private static void AppendRegistration(StringBuilder sb, ComponentSchemaModel model, int index)
        {
            sb.AppendLine();
            sb.Append("        private static void __Register").Append(index).AppendLine("()");
            sb.AppendLine("        {");
            if (model.Fields.Count > 0)
            {
                sb.Append("            var __probe = default(global::").Append(model.FullName).AppendLine(");");
                sb.Append("            ref byte __start = ref global::System.Runtime.CompilerServices.Unsafe.As<global::").Append(model.FullName).AppendLine(", byte>(ref __probe);");
            }
            sb.Append("            global::GameEngine.ECS.Ecs.RegisterComponentSchema(\"").Append(model.FullName).AppendLine("\",");
            sb.Append("                (uint)global::System.Runtime.CompilerServices.Unsafe.SizeOf<global::").Append(model.FullName).AppendLine(">(),");
            if (model.Fields.Count == 0)
            {
                sb.AppendLine("                global::System.Array.Empty<global::GameEngine.ECS.ComponentFieldDesc>());");
                sb.AppendLine("        }");
                return;
            }
            sb.AppendLine("                new global::GameEngine.ECS.ComponentFieldDesc[]");
            sb.AppendLine("                {");
            foreach (var field in model.Fields)
            {
                sb.Append("                    new global::GameEngine.ECS.ComponentFieldDesc(\"").Append(field.Name);
                sb.Append("\", __OffsetOf(ref __start, in __probe.@").Append(field.Name).Append("), ");
                sb.Append(field.Size).Append(", (global::GameEngine.ECS.ComponentFieldType)").Append(field.FieldType);
                if (field.AssetCategory != 0)
                    sb.Append(", ").Append(field.AssetCategory);
                sb.AppendLine("),");
            }
            sb.AppendLine("                });");
            sb.AppendLine("        }");
        }
    }

    // -----------------------------------------------------------------------
    // Data model
    // -----------------------------------------------------------------------

    internal sealed class ComponentSchemaModel : IEquatable<ComponentSchemaModel>
    {
        public string FullName = "";
        public Location? Location;
        public bool SchemaUnavailable;
        public List<ComponentFieldModel> Fields = new();
        public List<SkippedFieldModel> SkippedFields = new();

        public bool Equals(ComponentSchemaModel? other)
        {
            if (other is null) return false;
            if (ReferenceEquals(this, other)) return true;
            if (FullName != other.FullName
                || !Equals(Location, other.Location)
                || SchemaUnavailable != other.SchemaUnavailable
                || Fields.Count != other.Fields.Count
                || SkippedFields.Count != other.SkippedFields.Count)
                return false;
            for (int i = 0; i < Fields.Count; i++)
                if (!Fields[i].Equals(other.Fields[i])) return false;
            for (int i = 0; i < SkippedFields.Count; i++)
                if (!SkippedFields[i].Equals(other.SkippedFields[i])) return false;
            return true;
        }

        public override bool Equals(object? obj) => Equals(obj as ComponentSchemaModel);

        public override int GetHashCode()
        {
            int hash = FullName.GetHashCode();
            hash = hash * 31 + Fields.Count;
            return hash;
        }
    }

    internal sealed class ComponentFieldModel : IEquatable<ComponentFieldModel>
    {
        public string Name = "";
        public uint Size;
        public ushort FieldType;
        public ushort AssetCategory;

        public bool Equals(ComponentFieldModel? other)
        {
            if (other is null) return false;
            return Name == other.Name && Size == other.Size && FieldType == other.FieldType
                && AssetCategory == other.AssetCategory;
        }

        public override bool Equals(object? obj) => Equals(obj as ComponentFieldModel);
        public override int GetHashCode() => Name.GetHashCode() * 31 + FieldType;
    }

    internal sealed class SkippedFieldModel : IEquatable<SkippedFieldModel>
    {
        public string FieldName = "";
        public string FieldTypeName = "";

        public bool Equals(SkippedFieldModel? other)
        {
            if (other is null) return false;
            return FieldName == other.FieldName && FieldTypeName == other.FieldTypeName;
        }

        public override bool Equals(object? obj) => Equals(obj as SkippedFieldModel);
        public override int GetHashCode() => FieldName.GetHashCode();
    }
}
