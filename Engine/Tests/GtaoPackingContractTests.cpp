// Contract: GTAO packs rgb = encoded world-space bent normal ([0,1]) and a = visibility
// into rgba8 through the single shared Includes/gtao_encoding.glsl include, which rejects
// both the (0,0,0,1) black fallback and the (0.5,0.5,0.5,1) sky/missing sentinel.

#include <gtest/gtest.h>

#include "SssrShaderSource.h"

using GE::Tests::ReadSssrShaderSource;

TEST(GtaoPackingContract, ProducerAndWorldConsumerAgreeOnVisibilityAlpha)
{
    const std::string gtao = ReadSssrShaderSource("AmbientOcclusion/gtao.comp");
    ASSERT_FALSE(gtao.empty()) << "AmbientOcclusion/gtao.comp not found via GE_RENDERER_REPO_ROOT";
    EXPECT_NE(gtao.find("imageStore(uAO, pix, GE_GtaoEncode(bent_world, visibility))"), std::string::npos)
        << "GTAO packing is rgb = encoded bent normal, a = visibility; a change here must "
           "move the consumer in lockstep";

    const std::string consume = ReadSssrShaderSource("Includes/gtao_consume.glsl");
    ASSERT_FALSE(consume.empty()) << "gtao_consume.glsl not found via GE_RENDERER_REPO_ROOT";
    EXPECT_NE(consume.find("so.ao = min(so.ao, g.a)"), std::string::npos)
        << "the world-pass consumer reads visibility from .a";
}

TEST(GtaoPackingContract, ConsumerGuardsBlackFallbackAndMidGraySentinel)
{
    const std::string gtao = ReadSssrShaderSource("AmbientOcclusion/gtao.comp");
    ASSERT_FALSE(gtao.empty()) << "AmbientOcclusion/gtao.comp not found via GE_RENDERER_REPO_ROOT";
    EXPECT_NE(gtao.find("rgba8"), std::string::npos)
        << "gtao.comp must write rgba8 output";
    EXPECT_NE(gtao.find("GE_GtaoEncode(bent_world, visibility)"), std::string::npos)
        << "gtao.comp must encode bent normals into [0,1] via GE_GtaoEncode";

    const std::string encoding = ReadSssrShaderSource("Includes/gtao_encoding.glsl");
    ASSERT_FALSE(encoding.empty()) << "Includes/gtao_encoding.glsl not found via GE_RENDERER_REPO_ROOT";
    EXPECT_NE(encoding.find("kGtaoClearEncoded = vec4(0.5, 0.5, 0.5, 1.0)"), std::string::npos)
        << "gtao_encoding.glsl must define the (0.5,0.5,0.5,1) clear sentinel";
    EXPECT_NE(encoding.find("dot(encoded, encoded) <= 1e-4"), std::string::npos)
        << "gtao_encoding.glsl must reject the (0,0,0) black fallback before decode";
    EXPECT_NE(encoding.find("encoded * 2.0 - 1.0"), std::string::npos)
        << "gtao_encoding.glsl must decode [0,1] bent normals to [-1,1]";
    EXPECT_NE(encoding.find("dot(bent, bent) > 1e-3"), std::string::npos)
        << "gtao_encoding.glsl must reject the (0.5,0.5,0.5) sky/missing sentinel after decode";
    EXPECT_EQ(encoding.find("view_params.glsl"), std::string::npos)
        << "gtao_encoding.glsl must have no view_params.glsl dependency";

    const std::string geometry = ReadSssrShaderSource("AmbientOcclusion/gtao_geometry.glsl");
    ASSERT_FALSE(geometry.empty()) << "AmbientOcclusion/gtao_geometry.glsl not found via GE_RENDERER_REPO_ROOT";
    EXPECT_NE(geometry.find("#include \"Includes/gtao_encoding.glsl\""), std::string::npos)
        << "gtao_geometry.glsl must include Includes/gtao_encoding.glsl";
    EXPECT_EQ(geometry.find("GE_GtaoDecodeBentNormal"), std::string::npos)
        << "gtao_geometry.glsl must not duplicate GE_GtaoDecodeBentNormal";

    const std::string consume = ReadSssrShaderSource("Includes/gtao_consume.glsl");
    ASSERT_FALSE(consume.empty()) << "Includes/gtao_consume.glsl not found via GE_RENDERER_REPO_ROOT";
    EXPECT_NE(consume.find("#include \"gtao_encoding.glsl\""), std::string::npos)
        << "gtao_consume.glsl must include gtao_encoding.glsl";
    EXPECT_NE(consume.find("GE_GtaoDecode("), std::string::npos)
        << "gtao_consume.glsl must decode via GE_GtaoDecode";
    EXPECT_EQ(consume.find("g.rgb * 2.0 - 1.0"), std::string::npos)
        << "gtao_consume.glsl must not duplicate inline bent-normal decode";
}
