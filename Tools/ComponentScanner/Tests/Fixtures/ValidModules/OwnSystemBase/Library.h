#pragma once

// A library with a system base of its own, which the engine does not run.
namespace Library
{
class SystemBase
{
public:
    virtual ~SystemBase() = default;
    virtual void Update() = 0;
};

class Physics : public SystemBase
{
public:
    void Update() override {}
    void onUpdate() {}
};
}
