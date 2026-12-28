#pragma once

// A library that exports its types, with a system base of its own.
#define LIBRARY_API __declspec(dllexport)
namespace Library
{
class LIBRARY_API SystemBase
{
public:
    virtual ~SystemBase() = default;
    virtual void Update() = 0;
};

struct LIBRARY_API Physics : SystemBase
{
    void Update() override {}
    void onUpdate() {}
};
}
