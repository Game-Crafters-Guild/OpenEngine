// A shipping game's state: NDEBUG defined (and on non-MSVC toolchains, _DEBUG
// undefined), whatever this test binary's own configuration is. On MSVC _DEBUG
// selects the CRT flavor and cannot be toggled per translation unit.
#if !defined(NDEBUG)
#define NDEBUG 1
#endif
#if !defined(_MSC_VER) && defined(_DEBUG)
#undef _DEBUG
#endif

#define GE_ABI_LAYOUT_PROBE_FUNCTION MeasureEnginePublicTypeLayoutWithNDebug
#include "EngineHostAbiLayoutProbeBody.inl"
