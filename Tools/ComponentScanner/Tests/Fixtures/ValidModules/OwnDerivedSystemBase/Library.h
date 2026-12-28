#pragma once

// A library with a system base of its own that has a base itself.
namespace Library
{
struct Object
{
    virtual ~Object() = default;
};

struct SystemBase : Object
{
    virtual void Update() = 0;
};

struct Physics : SystemBase
{
    void Update() override {}
    void onUpdate() {}
};
}
