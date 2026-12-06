#pragma once

// ComponentRegistrationLite.h — component registration for user-script DLLs.
//
// Same macro surface as Components/ComponentRegistration.h, so a generated translation unit compiles
// against either header: both include ComponentRegistrationCommon.h. This file adds only the six
// macros that call RegisterReflectedBlobComponent<T>.
//
// What differs is the self-registration. A user DLL has no engine system using
// View<T> for its components, so no C++ component handler is registered automatically;
// registration here also installs a blob handler keyed on the component's type id
// so the ECS can move and store the component by id + size, and the Add Component
// menu adds it through World::SetComponentBytesImmediate:
//
//   * ComponentFieldRegistry — field table + canonical type name (same as the engine)
//   * ComponentRegistry      — blob handler for type-erased storage and movement
//   * ComponentFactory       — creator built from the component's default bytes
//
// The ComponentScanner emits an include of THIS header (not ComponentRegistration.h)
// when run in --detect-base (user) mode. The two headers are never co-included in one
// translation unit: they define the same names for their two registration strategies.
//
// Place GE_REGISTER_COMPONENT_* in a .cpp, never a header: GE_REFLECT defines an
// explicit specialization of Reflection<T>, which must have exactly one definition.

#include "Components/ComponentRegistrationCommon.h"  // metadata helpers, strategy-free macros, RegisterReflectedBlobComponent

// GE_REGISTER_COMPONENT(Type, field, ...) — field table + self-registration, addable
// in the Add Component menu by default. Fully-qualified type name; 1-24 fields; caller
// supplies the trailing ';'.
#define GE_REGISTER_COMPONENT(TypeName, ...)                                       \
    GE_REFLECT(TypeName, __VA_ARGS__);                                             \
    namespace {                                                                    \
    [[maybe_unused]] const bool GE_PP_CONCAT(ge_auto_register_, __LINE__) =        \
        ::GameEngine::Components::RegisterReflectedBlobComponent<TypeName>(true);  \
    }

// GE_REGISTER_COMPONENT_NO_ADD(Type, ...) — same, but NOT offered in the Add menu.
#define GE_REGISTER_COMPONENT_NO_ADD(TypeName, ...)                                \
    GE_REFLECT(TypeName, __VA_ARGS__);                                             \
    namespace {                                                                    \
    [[maybe_unused]] const bool GE_PP_CONCAT(ge_auto_register_, __LINE__) =        \
        ::GameEngine::Components::RegisterReflectedBlobComponent<TypeName>(false); \
    }

// Close a cap-free registration block opened with GE_REGISTER_COMPONENT_BEGIN (the block
// form is documented in ComponentRegistrationCommon.h). _END self-terminates (no trailing
// ';' needed). Use _END_NO_ADD to reflect the component without offering it in the
// editor's Add Component menu.
#define GE_REGISTER_COMPONENT_END(TypeName)                                        \
    GE_REFLECT_END(TypeName);                                                      \
    namespace {                                                                    \
    [[maybe_unused]] const bool GE_PP_CONCAT(ge_auto_register_, __LINE__) =        \
        ::GameEngine::Components::RegisterReflectedBlobComponent<TypeName>(true);  \
    }

#define GE_REGISTER_COMPONENT_END_NO_ADD(TypeName)                                 \
    GE_REFLECT_END(TypeName);                                                      \
    namespace {                                                                    \
    [[maybe_unused]] const bool GE_PP_CONCAT(ge_auto_register_, __LINE__) =        \
        ::GameEngine::Components::RegisterReflectedBlobComponent<TypeName>(false); \
    }

// A component with no fields (a tag, "// @ge-tag"), as in ComponentRegistration.h.
#define GE_REGISTER_TAG_COMPONENT(TypeName)                                        \
    GE_REFLECT_TAG(TypeName);                                                      \
    namespace {                                                                    \
    [[maybe_unused]] const bool GE_PP_CONCAT(ge_auto_register_, __LINE__) =        \
        ::GameEngine::Components::RegisterReflectedBlobComponent<TypeName>(true);  \
    }

#define GE_REGISTER_TAG_COMPONENT_NO_ADD(TypeName)                                 \
    GE_REFLECT_TAG(TypeName);                                                      \
    namespace {                                                                    \
    [[maybe_unused]] const bool GE_PP_CONCAT(ge_auto_register_, __LINE__) =        \
        ::GameEngine::Components::RegisterReflectedBlobComponent<TypeName>(false); \
    }
