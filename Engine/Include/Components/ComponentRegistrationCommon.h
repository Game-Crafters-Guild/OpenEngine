#pragma once

// ComponentRegistrationCommon.h — the part of component registration that does not
// depend on how a component self-registers.
//
// Both registration functions live here: RegisterReflectedTypedComponent<T> for the engine
// (ComponentRegistration.h) and RegisterReflectedBlobComponent<T> for a user DLL (ComponentRegistrationLite.h).
// Each header adds only the six macros that call its function, so both give the same macro surface.
//
// That identity is a hard requirement, not a convenience: ComponentScanner emits the
// same macros in both modes and only switches which registration header it includes
// (Tools/ComponentScanner/ReflectionEmitter.cpp). A macro defined in one header and not the
// other is a compile error in generated code.
//
// Place GE_REGISTER_COMPONENT_* and the metadata macros in a .cpp when you can. A header registers the component again in
// each file that includes it. Keep all macros of one component in one file: each registration removes the marks, flags,
// ranges, labels and tooltips that another file gave it.

#include "ECS/ECS.h"                    // GetComponentTypeId<T>, Component concept, ComponentTypeId
#include "ECS/Reflection.h"             // GE_REFLECT_BEGIN/_FIELD/_END, FieldFlags, EnumNameValue, GE_PP_RUN_AT_LOAD
#include "ECS/Component/ComponentFieldRegistry.h" // ComponentFieldRegistry
#include "ECS/Component/ComponentTypeName.h"      // ComponentTypeName<T>
#include "ECS/Component/ComponentFactory.h"       // ComponentFactory::RegisterDefaultBytes
#include "ECS/Component/ComponentRegistry.h"      // RegisterBlobComponent / GetComponentInfo
#include "Components/MathReflectionTraits.h"  // Vector2/3/4 + Quaternion -> Vec/Quat field types
#include "Components/RenderLayerMaskReflectionTraits.h"  // Rendering::RenderLayerMask -> RenderLayerMask field type

#include <cstdint>
#include <limits>  // generated code passes std::numeric_limits<float>::infinity() for an open range maximum
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

namespace GameEngine {
namespace Components {

// Register a GE_REFLECT'd component: field table and canonical type name, and for a default-constructible
// ECS component its default bytes in the factory (a helper struct gets the field table only). `addable`
// sets only whether the Add Component menu offers it. Safe at static init: the registries are lazy statics.
template <class T>
inline bool RegisterReflectedTypedComponent(bool addable)
{
    const ECS::ComponentTypeId id = ECS::GetComponentTypeId<T>();
    ECS::ComponentFieldRegistry::Register(id, ECS::GetReflectedFields<T>(), ECS::ComponentTypeName<T>());
    if constexpr (ECS::Component<T> && std::is_default_constructible_v<T>)
    {
        const T defaults{};
        ECS::ComponentFactory::RegisterDefaultBytes(id, &defaults, sizeof(T), addable);
    }
    return true;
}

// Register a GE_REFLECT'd component the type-erased way: field table and canonical name, a blob handler
// that the ECS manages by id and size, and the default bytes. `addable` sets only whether the Add Component
// menu offers it. Safe at static init and across reloads: an engine-owned blob handler is reused.
template <class T>
inline bool RegisterReflectedBlobComponent(bool addable)
{
    const ECS::ComponentTypeId id = ECS::GetComponentTypeId<T>();
    ECS::ComponentFieldRegistry::Register(id, ECS::GetReflectedFields<T>(), ECS::ComponentTypeName<T>());
    if constexpr (ECS::Component<T> && std::is_default_constructible_v<T>)
    {
        // Handler, field table and factory share one id: GetComponentTypeId<T>() is the id RegisterBlobComponent
        // derives. Only blob handlers are re-owned; a typed handler keeps its old image until a typed registrar
        // replaces it. A type that a module owns keeps its size until the reload migrator repacks the live columns.
        const auto* registered = ECS::ComponentRegistry::GetComponentInfo(id);
        const bool hasOwner = registered && registered->Module.IsSet();
        ECS::ComponentRegistry::RegisterBlobComponent(std::string(ECS::ComponentTypeName<T>()),
                                                      hasOwner ? registered->Size : sizeof(T));
        // Always record the default bytes so hot-reload migration runs even on hidden (NO_ADD)
        // components; `addable` only gates whether it appears in the Add Component menu.
        const T defaults{};
        ECS::ComponentFactory::RegisterDefaultBytes(id, &defaults, sizeof(T), addable);
    }
    return true;
}

// Apply per-field policy flags (Hidden / ReadOnly / Transient) to a reflected component.
// Must run after the component is registered (GE_REFLECT_FIELD_FLAGS is placed after the
// GE_REGISTER_COMPONENT block). Returns true so it can seed a file-scope static.
template <class T>
inline bool SetReflectedFieldFlags(std::string_view fieldName, ECS::FieldFlags flags)
{
    ECS::ComponentFieldRegistry::SetFieldFlags(ECS::GetComponentTypeId<T>(), fieldName, flags);
    return true;
}

// Bind inspector slider bounds [minValue, maxValue] to a reflected field (by name).
// Must run after the component is registered. Returns true so it can seed a
// file-scope static; also callable directly (e.g. from a module-init function).
template <class T>
inline bool SetReflectedFieldRange(std::string_view fieldName, float minValue, float maxValue)
{
    ECS::ComponentFieldRegistry::SetFieldRange(ECS::GetComponentTypeId<T>(), fieldName, minValue,
                                               maxValue);
    return true;
}

// Bind editor tooltip text to a reflected field. The tooltip string is non-owning;
// pass a string literal or other static storage. Must run after registration.
template <class T>
inline bool SetReflectedFieldTooltip(std::string_view fieldName, std::string_view tooltip)
{
    ECS::ComponentFieldRegistry::SetFieldTooltip(ECS::GetComponentTypeId<T>(), fieldName, tooltip);
    return true;
}

// Bind the editor's row label to a reflected field. Non-owning, like the tooltip. Must run
// after registration.
template <class T>
inline bool SetReflectedFieldLabel(std::string_view fieldName, std::string_view label)
{
    ECS::ComponentFieldRegistry::SetFieldLabel(ECS::GetComponentTypeId<T>(), fieldName, label);
    return true;
}

// Mark a reflected component as non-serializable (scene save/load skips it — it's runtime/derived
// state rebuilt at runtime). Must run after the component is registered. Returns true to seed a
// file-scope static. Emitted by the scanner for "// [DoNotSerialize]"-marked components.
template <class T>
inline bool MarkComponentDoNotSerialize()
{
    ECS::ComponentFieldRegistry::SetComponentDoNotSerialize(ECS::GetComponentTypeId<T>());
    return true;
}

// Mark a reflected component as editor-only (a game export strips its lines from staged scenes;
// the entity stays). Must run after the component is registered. Returns true to seed a
// file-scope static. Emitted by the scanner for "// @ge-editor-only"-marked components.
template <class T>
inline bool MarkComponentEditorOnly()
{
    ECS::ComponentFieldRegistry::SetComponentEditorOnly(ECS::GetComponentTypeId<T>());
    return true;
}

// Mark a reflected structure as a part of other components. Must run after the component is registered. Returns true to
// seed a file-scope static. Emitted by the scanner for a structure that a field of another component holds.
template <class T>
inline bool MarkComponentHeldByOthers()
{
    ECS::ComponentFieldRegistry::SetComponentHeldByOthers(ECS::GetComponentTypeId<T>());
    return true;
}

// Mark a reflected component as one a script may not write (engine-owned or engine-internal);
// `writer` is the system that writes it, a string literal. Must run after the component is
// registered. Returns true to seed a file-scope static. Emitted by the scanner for components
// carrying a struct-level "// @ge-readonly" or "// @ge-engine-internal" marker.
template <class T>
inline bool MarkComponentScriptWrite(ECS::ScriptWrite access, std::string_view writer)
{
    ECS::ComponentFieldRegistry::SetComponentScriptWrite(ECS::GetComponentTypeId<T>(), access, writer);
    return true;
}

// Bind a reflected enum field to its value-name table so the scene serializer writes/reads the
// enumerator name (integer fallback) and the inspector can show a dropdown. Must run after the
// component is registered. Returns true to seed a file-scope static. Emitted by the scanner for
// fields whose type is an enum it discovered, paired with the constexpr table it also emits.
// IsNamedType is false when the compiler found that the field's type is not the enum `enumName` of the
// table: the field then keeps its number, and the log says so.
template <class T, bool IsNamedType>
inline bool RegisterReflectedFieldEnum(std::string_view fieldName, std::string_view enumName,
                                       std::span<const ECS::EnumNameValue> table)
{
    if constexpr (IsNamedType)
        ECS::ComponentFieldRegistry::SetFieldEnum(ECS::GetComponentTypeId<T>(), fieldName, table);
    else
        ECS::ComponentFieldRegistry::ReportFieldEnumMismatch(ECS::GetComponentTypeId<T>(), fieldName, enumName);
    return true;
}

} // namespace Components
} // namespace GameEngine

// Cap-free registration block openers. GE_REGISTER_COMPONENT_END / _END_NO_ADD close the
// block and live in the two registration headers, because closing the block is what
// performs the self-registration:
//
//     GE_REGISTER_COMPONENT_BEGIN(MyGame::Foo)
//         GE_REGISTER_COMPONENT_FIELD(MyGame::Foo, A)
//         GE_REGISTER_COMPONENT_FIELD(MyGame::Foo, B)
//     GE_REGISTER_COMPONENT_END(MyGame::Foo)            // addable (_END_NO_ADD to hide)
//
// The cap-free form has no field-count limit (the variadic GE_REGISTER_COMPONENT is capped
// by its hand-unrolled FOR_EACH); the scanner emits this form for every reflected component.
#define GE_REGISTER_COMPONENT_BEGIN(TypeName) GE_REFLECT_BEGIN(TypeName)

#define GE_REGISTER_COMPONENT_FIELD(TypeName, FieldName) GE_REFLECT_FIELD(TypeName, FieldName)

// GE_REFLECT_FIELD_FLAGS(Type, Field, flags) — mark one reflected field Hidden
// and/or ReadOnly (e.g. ::GameEngine::ECS::FieldFlags::ReadOnly). Place AFTER the
// type's GE_REGISTER_COMPONENT line; the field is matched by name. Used to keep a
// field out of the inspector or block set_component from writing it.
#define GE_REFLECT_FIELD_FLAGS(TypeName, FieldName, Flags)                         \
    GE_PP_RUN_AT_LOAD(bool, ge_field_flags_,                                       \
        ::GameEngine::Components::SetReflectedFieldFlags<TypeName>(#FieldName, (Flags)))

// GE_REFLECT_FIELD_TRANSIENT(Type, Field) — mark a reflected field as runtime-only so the scene
// serializer skips it (the value is rebuilt at runtime, e.g. a live physics body handle). Place
// AFTER the type's GE_REGISTER_COMPONENT line; the field is matched by name.
#define GE_REFLECT_FIELD_TRANSIENT(TypeName, FieldName)                            \
    GE_REFLECT_FIELD_FLAGS(TypeName, FieldName, ::GameEngine::ECS::FieldFlags::Transient)

// GE_REFLECT_FIELD_TOOLTIP(Type, Field, TooltipText) — attach editor tooltip text
// to one reflected field. TooltipText should be a string literal or static storage.
#define GE_REFLECT_FIELD_TOOLTIP(TypeName, FieldName, TooltipText)                 \
    GE_PP_RUN_AT_LOAD(bool, ge_field_tooltip_,                                     \
        ::GameEngine::Components::SetReflectedFieldTooltip<TypeName>(#FieldName, (TooltipText)))

// GE_REFLECT_FIELD_LABEL(Type, Field, LabelText) — the words the editor's row shows for one
// reflected field instead of its identifier as words. The scanner emits it for "// @ge-label".
#define GE_REFLECT_FIELD_LABEL(TypeName, FieldName, LabelText)                     \
    GE_PP_RUN_AT_LOAD(bool, ge_field_label_,                                       \
        ::GameEngine::Components::SetReflectedFieldLabel<TypeName>(#FieldName, (LabelText)))

// GE_REFLECT_FIELD_RANGE(Type, Field, Min, Max) — bind inspector bounds to one
// reflected float field; the float row clamps edits to [Min, Max]. Pass
// std::numeric_limits<float>::infinity() as Max for an open maximum. The scanner
// emits this for fields carrying a range marker comment (MarkerScanner.cs).
#define GE_REFLECT_FIELD_RANGE(TypeName, FieldName, MinValue, MaxValue)            \
    GE_PP_RUN_AT_LOAD(bool, ge_field_range_,                                       \
        ::GameEngine::Components::SetReflectedFieldRange<TypeName>(#FieldName, (MinValue), (MaxValue)))

// GE_REFLECT_COMPONENT_DONOTSERIALIZE(Type) — exclude a reflected component from scene save/load
// (runtime/derived state). Place AFTER the type's GE_REGISTER_COMPONENT line. The scanner emits
// this for components carrying a "// [DoNotSerialize]" marker comment.
#define GE_REFLECT_COMPONENT_DONOTSERIALIZE(TypeName)                              \
    GE_PP_RUN_AT_LOAD(bool, ge_donotserialize_,                                    \
        ::GameEngine::Components::MarkComponentDoNotSerialize<TypeName>())

// GE_REFLECT_COMPONENT_EDITORONLY(Type) — strip a reflected component from game exports: its
// lines leave every staged scene and the entity keeps its other components (SceneExportStrip.h).
// Place AFTER the type's GE_REGISTER_COMPONENT line. The scanner emits this for components
// carrying a "// @ge-editor-only" marker comment.
#define GE_REFLECT_COMPONENT_EDITORONLY(TypeName)                                  \
    GE_PP_RUN_AT_LOAD(bool, ge_editoronly_,                                        \
        ::GameEngine::Components::MarkComponentEditorOnly<TypeName>())

// GE_REFLECT_COMPONENT_HELD_BY_OTHERS(Type) — a structure that a field of another component holds and that no entity
// adds on its own: a component of the same short name has that name in a scene. Place AFTER the type's
// GE_REGISTER_COMPONENT line. The scanner emits this for each such structure.
#define GE_REFLECT_COMPONENT_HELD_BY_OTHERS(TypeName)                              \
    GE_PP_RUN_AT_LOAD(bool, ge_heldbyothers_,                                      \
        ::GameEngine::Components::MarkComponentHeldByOthers<TypeName>())

// GE_REFLECT_COMPONENT_ENGINE_OWNED(Type, "writer") / GE_REFLECT_COMPONENT_ENGINE_INTERNAL(Type,
// "writer") — a script may not write the component (the scripting ABI's SetComponentBytesFromScript
// refuses it and names the writer). Place AFTER the type's GE_REGISTER_COMPONENT line. The scanner
// emits these for a struct-level "// @ge-readonly <writer>" or "// @ge-engine-internal <writer>".
#define GE_REFLECT_COMPONENT_ENGINE_OWNED(TypeName, Writer)                        \
    GE_PP_RUN_AT_LOAD(bool, ge_engineowned_,                                       \
        ::GameEngine::Components::MarkComponentScriptWrite<TypeName>(              \
            ::GameEngine::ECS::ScriptWrite::EngineOwned, (Writer)))

#define GE_REFLECT_COMPONENT_ENGINE_INTERNAL(TypeName, Writer)                     \
    GE_PP_RUN_AT_LOAD(bool, ge_engineinternal_,                                    \
        ::GameEngine::Components::MarkComponentScriptWrite<TypeName>(              \
            ::GameEngine::ECS::ScriptWrite::EngineInternal, (Writer)))

// Enum value-name tables. C++ can't reflect enumerator names before C++26, so the build-time
// ComponentScanner — which sees the enum declaration — emits one constexpr table per enum used by a
// reflected field, then binds it to that field with GE_REFLECT_ENUM_FIELD (placed after the
// component block, like GE_REFLECT_FIELD_FLAGS). The table is file-local constexpr storage (rodata,
// no allocation); the field holds a non-owning span into it.
//
//     GE_REFLECT_ENUM_TABLE_BEGIN(LightType)
//         GE_REFLECT_ENUM_TABLE_VALUE("Directional", 0)
//         GE_REFLECT_ENUM_TABLE_VALUE("Point", 1)
//     GE_REFLECT_ENUM_TABLE_END()
//     GE_REFLECT_ENUM_CHECK_BEGIN(LightType)
//         GE_REFLECT_ENUM_CHECK_VALUE(Directional)
//         GE_REFLECT_ENUM_CHECK_VALUE(Point)
//     GE_REFLECT_ENUM_CHECK_END()
//     ...
//     GE_REFLECT_ENUM_FIELD(GameEngine::Components::Light, Type, LightType)
//
// TableId is a bare identifier the scanner derives from the enum's simple name.
#define GE_REFLECT_ENUM_TABLE_BEGIN(TableId)                                       \
    namespace GeEnumTables {                                                       \
    static constexpr ::GameEngine::ECS::EnumNameValue TableId[] = {

#define GE_REFLECT_ENUM_TABLE_VALUE(NameStr, Value)                                \
    ::GameEngine::ECS::EnumNameValue{ (NameStr), static_cast<::std::int64_t>(Value) },

// An enumerator with the editor's words for it ("// @ge-label Text" on the enumerator's line).
#define GE_REFLECT_ENUM_TABLE_LABELED_VALUE(NameStr, Value, LabelStr)              \
    ::GameEngine::ECS::EnumNameValue{ (NameStr), static_cast<::std::int64_t>(Value), (LabelStr) },

#define GE_REFLECT_ENUM_TABLE_END() }; }

// The check of a table, with a VALUE line for each line of it in the same order: true when the field's type is an enum
// with each enumerator and its value. The scanner reads text and can find another enum of that name, so the compiler
// decides. The suffix keeps the name of the function apart from a macro such as Yield() in the Windows headers.
#define GE_REFLECT_ENUM_CHECK_BEGIN(TableId)                                       \
    namespace GeEnumChecks {                                                       \
    template <class GeCheckedType>                                                 \
    constexpr bool TableId##Check()                                                \
    {                                                                              \
        bool isSame = ::std::is_enum_v<GeCheckedType>;                             \
        [[maybe_unused]] const ::GameEngine::ECS::EnumNameValue* entry = ::GeEnumTables::TableId;

#define GE_REFLECT_ENUM_CHECK_VALUE(Enumerator)                                    \
        if constexpr (requires { static_cast<::std::int64_t>(GeCheckedType::Enumerator); }) \
            isSame = isSame && static_cast<::std::int64_t>(GeCheckedType::Enumerator) == (entry++)->Value; \
        else                                                                       \
            isSame = false;

#define GE_REFLECT_ENUM_CHECK_END()                                                \
        return isSame;                                                             \
    }                                                                              \
    }

// GE_REFLECT_ENUM_FIELD(Type, Field, TableId) — bind a reflected field to an enum table emitted
// above, when the check of the table accepts the field's type (for an array, the type of its elements).
// Place AFTER the type's GE_REGISTER_COMPONENT line; the field is matched by name.
#define GE_REFLECT_ENUM_FIELD(TypeName, FieldName, TableId)                        \
    GE_PP_RUN_AT_LOAD(bool, ge_enum_field_,                                        \
        ::GameEngine::Components::RegisterReflectedFieldEnum<                      \
            TypeName, ::GeEnumChecks::TableId##Check<::std::remove_all_extents_t<decltype(TypeName::FieldName)>>()>( \
            #FieldName, #TableId, ::GeEnumTables::TableId))
