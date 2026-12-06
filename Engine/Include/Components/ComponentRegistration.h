#pragma once

// GE_REGISTER_COMPONENT — declarative, self-registering component reflection.
//
// One macro per component (in a .cpp — the engine's ComponentReflection.cpp, a
// generated TU, or a user component's .cpp) declares the field table AND wires
// it into the runtime registries at static-init time:
//   * ComponentFieldRegistry  — field table + canonical type name (drives the
//     default inspector drawer and the editor's derived display name)
//   * ComponentFactory         — default-construct/add by type id (scene load + Add menu)
//
// This replaces a hand-maintained central registration list: adding a component
// is one macro line next to its fields. A build-time header scanner emits these
// same calls for zero boilerplate.
//
// The engine side of registration: the six macros that call RegisterReflectedTypedComponent<T>
// (ComponentRegistrationCommon.h). A user-script DLL includes ComponentRegistrationLite.h, which defines
// the same macro names for the blob path, so the two headers are never in one translation unit.
//
// Place in a .cpp, never a header: GE_REFLECT defines an explicit specialization
// of Reflection<T>, which must have exactly one definition, and keeping it out of
// headers avoids an engine-wide recompile.

#include "Components/ComponentRegistrationCommon.h"  // metadata helpers, strategy-free macros, RegisterReflectedTypedComponent

// GE_REGISTER_COMPONENT(Type, field, field, ...) — field table + self-registration,
// addable in the Add Component menu by default. Fully-qualified type name;
// 1-24 fields; caller supplies the trailing ';'.
#define GE_REGISTER_COMPONENT(TypeName, ...)                                       \
    GE_REFLECT(TypeName, __VA_ARGS__);                                             \
    namespace {                                                                    \
    [[maybe_unused]] const bool GE_PP_CONCAT(ge_auto_register_, __LINE__) =        \
        ::GameEngine::Components::RegisterReflectedTypedComponent<TypeName>(true); \
    }

// GE_REGISTER_COMPONENT_NO_ADD(Type, ...) — same, but NOT offered in the Add menu.
// For data helpers and components that are added by other means.
#define GE_REGISTER_COMPONENT_NO_ADD(TypeName, ...)                                \
    GE_REFLECT(TypeName, __VA_ARGS__);                                             \
    namespace {                                                                    \
    [[maybe_unused]] const bool GE_PP_CONCAT(ge_auto_register_, __LINE__) =        \
        ::GameEngine::Components::RegisterReflectedTypedComponent<TypeName>(false); \
    }

// Close a block opened with GE_REGISTER_COMPONENT_BEGIN (ComponentRegistrationCommon.h); no
// trailing ';'. _END_NO_ADD keeps the type out of the Add Component menu: the scanner emits it
// for a struct marked // @ge-no-add and for a struct another component's field holds.
#define GE_REGISTER_COMPONENT_END(TypeName)                                        \
    GE_REFLECT_END(TypeName);                                                      \
    namespace {                                                                    \
    [[maybe_unused]] const bool GE_PP_CONCAT(ge_auto_register_, __LINE__) =        \
        ::GameEngine::Components::RegisterReflectedTypedComponent<TypeName>(true); \
    }

#define GE_REGISTER_COMPONENT_END_NO_ADD(TypeName)                                 \
    GE_REFLECT_END(TypeName);                                                      \
    namespace {                                                                    \
    [[maybe_unused]] const bool GE_PP_CONCAT(ge_auto_register_, __LINE__) =        \
        ::GameEngine::Components::RegisterReflectedTypedComponent<TypeName>(false); \
    }

// A component with no fields (a tag, "// @ge-tag"): an empty field table and the same
// self-registration. _NO_ADD keeps it out of the Add Component menu.
#define GE_REGISTER_TAG_COMPONENT(TypeName)                                        \
    GE_REFLECT_TAG(TypeName);                                                      \
    namespace {                                                                    \
    [[maybe_unused]] const bool GE_PP_CONCAT(ge_auto_register_, __LINE__) =        \
        ::GameEngine::Components::RegisterReflectedTypedComponent<TypeName>(true); \
    }

#define GE_REGISTER_TAG_COMPONENT_NO_ADD(TypeName)                                 \
    GE_REFLECT_TAG(TypeName);                                                      \
    namespace {                                                                    \
    [[maybe_unused]] const bool GE_PP_CONCAT(ge_auto_register_, __LINE__) =        \
        ::GameEngine::Components::RegisterReflectedTypedComponent<TypeName>(false); \
    }
