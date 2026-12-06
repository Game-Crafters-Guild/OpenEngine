#pragma once

// Required components: a component type declares the components an entity must
// also hold whenever it holds that type.
//
//   template <> struct GameEngine::ECS::Detail::RequiredComponents<MyComponent>
//   { using type = TypeList<Transform, Parent>; };
//
// Declare the specialization in the component's own header, after the types it
// names: every image that registers the component must see the same list.
//
// The registry records each type's direct requirements when it registers
// (ComponentRegistry::RegisterComponent). The World resolves the closure at
// every structural add and creation, placing all required columns in one move.
// Unsupplied required columns start at their default value; existing ones keep
// their value. Removing a required component is refused with an error log while
// any requiring component stays on the entity. Remove every requirer first.

namespace GameEngine::ECS::Detail
{

template <typename... Ts>
struct TypeList
{
};

template <typename T>
struct RequiredComponents
{
    using type = TypeList<>;
};

} // namespace GameEngine::ECS::Detail
