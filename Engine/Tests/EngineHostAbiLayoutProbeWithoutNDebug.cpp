// The engine's Debug and DebugFast state: NDEBUG undefined (and on non-MSVC
// toolchains, _DEBUG defined), whatever this test binary's own configuration is.
// On MSVC _DEBUG selects the CRT flavor and cannot be toggled per translation unit.
#if defined(NDEBUG)
#undef NDEBUG
#endif
#if !defined(_MSC_VER) && !defined(_DEBUG)
#define _DEBUG 1
#endif

#define GE_ABI_LAYOUT_PROBE_FUNCTION MeasureEnginePublicTypeLayoutWithoutNDebug
#include "EngineHostAbiLayoutProbeBody.inl"
