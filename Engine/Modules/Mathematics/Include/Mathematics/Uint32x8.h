#pragma once

#include "Mathematics/Float8.h"
#if defined(__AVX2__)
#include "Mathematics/Avx2Uint32x8.h"
#else
#include "Mathematics/ScalarUint32x8.h"
#endif

namespace GameEngine::Mathematics
{

/// Eight unsigned 32-bit lanes beside the lanes of Float8, for the integer part of row code such as a
/// lattice hash. Both implementations give the bits of the same scalar code in each lane. A comparison
/// gives a Float8::Mask for Float8::Select. The rules of Float8 apply, GE_VECTORCALL included.
#if defined(__AVX2__)
using Uint32x8 = Float8Detail::Avx2Uint32x8;
#else
using Uint32x8 = Float8Detail::ScalarUint32x8;
#endif

} // namespace GameEngine::Mathematics
