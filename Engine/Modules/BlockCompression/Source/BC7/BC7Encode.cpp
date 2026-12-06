#include "BlockCompression/BC7.h"

#include <array>
#include <cassert>
#include <cstddef>

#if defined(GE_HAVE_BC7E)
#include <bc7e_isa_ispc.h>
#include <bc7e_ispc.h>
#endif

namespace GameEngine::BlockCompression
{

#if defined(GE_HAVE_BC7E)
namespace
{
constexpr std::size_t kProfileCount = static_cast<std::size_t>(BC7Profile::Slow) + 1;
constexpr std::size_t kAlphaWeightIndex = 3;

using ProfileParamsTable = std::array<ispc::bc7e_compress_block_params, kProfileCount>;

// bc7e's tables are global and filled once here; bc7e_compress_blocks writes zero blocks when it
// runs before that, so every encode takes its parameters from ProfileParams.
ProfileParamsTable MakeProfileParams()
{
    ispc::bc7e_compress_block_init();
    ProfileParamsTable params{};
    ispc::bc7e_compress_block_params_init_slow(&params[static_cast<std::size_t>(BC7Profile::Slow)],
                                              /*perceptual=*/false);
    return params;
}

const ispc::bc7e_compress_block_params& ProfileParams(BC7Profile profile)
{
    static const ProfileParamsTable params = MakeProfileParams();
    return params[static_cast<std::size_t>(profile)];
}

const char* InstructionSetName()
{
    switch (ispc::bc7e_isa())
    {
    case 1: return "sse4";
    case 2: return "avx2";
    case 3: return "avx512";
    case 4: return "neon";
    default: return "unknown";
    }
}
} // namespace
#endif

std::string_view BC7EncoderVersion()
{
#if defined(BC7E_VERSION)
    return BC7E_VERSION;
#else
    return "none";
#endif
}

std::string_view BC7EncoderInstructionSet()
{
#if defined(GE_HAVE_BC7E)
    static const char* const name = InstructionSetName();
    return name;
#else
    return "none";
#endif
}

void EncodeBC7Blocks(std::span<const uint32> texels, std::span<uint8> blocks, const BC7EncodeSettings& settings)
{
    const std::size_t blockCount = blocks.size() / kBC7BlockBytes;
    assert(blocks.size() % kBC7BlockBytes == 0 && texels.size() == blockCount * kBC7BlockTexels &&
           "BC7 encode: the texels do not fill the blocks");
#if defined(GE_HAVE_BC7E)
    const ispc::bc7e_compress_block_params& base = ProfileParams(settings.Profile);
    ispc::bc7e_compress_block_params weighted;
    const ispc::bc7e_compress_block_params* params = &base;
    if (settings.AlphaWeight != 1)
    {
        weighted = base;
        weighted.m_weights[kAlphaWeightIndex] *= settings.AlphaWeight;
        params = &weighted;
    }
    ispc::bc7e_compress_blocks(static_cast<uint32>(blockCount), reinterpret_cast<uint64*>(blocks.data()), texels.data(),
                               params);
#else
    (void)texels;
    (void)blocks;
    (void)settings;
    assert(false && "BC7 encode: bc7e is not compiled in (BC7EncoderInstructionSet is none)");
#endif
}

} // namespace GameEngine::BlockCompression
