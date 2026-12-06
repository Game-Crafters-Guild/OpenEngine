// Fixture of GenerateEngineExportsDefFilterTest.cmake: one object that defines a
// symbol for each filter rule of cmake/GenerateEngineExportsDef.cmake, except the
// `__@@_PchSym_@` rule: a C++ name cannot hold `@`. The test compiles it without
// headers, so the names below are the only declarations.

using SizeType = decltype(sizeof(0));

// The PCH sentinel `__` without DATA.
extern "C" int __() { return 0; }

// The CRT inline helpers: each name of _GE_CRT_INLINE_NAMES.
extern "C" int wmemcmp() { return 0; }
extern "C" int wmemcpy() { return 0; }
extern "C" int wmemset() { return 0; }
extern "C" int wmemchr() { return 0; }
extern "C" int wmemmove() { return 0; }
extern "C" int vsnprintf() { return 0; }
extern "C" int vsnprintf_s() { return 0; }
extern "C" int vsnprintf_l() { return 0; }
extern "C" int vsnprintf_s_l() { return 0; }
extern "C" int vsnwprintf() { return 0; }
extern "C" int vsnwprintf_s() { return 0; }
extern "C" int snprintf() { return 0; }
extern "C" int snprintf_s() { return 0; }
extern "C" int swprintf() { return 0; }
extern "C" int swprintf_s() { return 0; }
extern "C" int sprintf() { return 0; }
extern "C" int sprintf_s() { return 0; }

// The private C dependency helpers: each name of _GE_PRIVATE_C_DEPENDENCY_NAMES.
extern "C" int next_token() { return 0; }
extern "C" int te_free_parameters() { return 0; }

// An NVTX v3 trampoline.
extern "C" int nvtxRangePushA_v3() { return 0; }

// A DATA symbol.
int ExportedData = 1;

// The four global allocation functions.
void* operator new(SizeType) { return nullptr; }
void operator delete(void*) noexcept {}
void* operator new[](SizeType) { return nullptr; }
void operator delete[](void*) noexcept {}

namespace GE
{
    // Engine exports. The second one has a CRT name inside its decorated name,
    // so a CRT rule that is not anchored to the whole line drops it.
    int KeptExport() { return 1; }
    int snprintf() { return 2; }

    // A template function instantiation.
    template <typename T> int TemplateFunction(T value) { return static_cast<int>(value); }
    template int TemplateFunction<int>(int);

    // A member function and an operator of a template class instantiation.
    template <typename T> struct Box
    {
        int Get() { return 3; }
        Box& operator=(const Box&) { return *this; }
    };
    template struct Box<int>;

    // A lambda call operator. The inline function makes it an external symbol.
    inline int CallInlineLambda()
    {
        auto lambda = [] { return 4; };
        return lambda();
    }
    int CallLambda() { return CallInlineLambda(); }
}
