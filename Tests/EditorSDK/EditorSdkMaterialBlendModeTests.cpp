// The named modes of the material inspector's Blend row (Editor/Materials/MaterialBlendMode.h): each
// mode is one `blend` block of the material file and reads back as itself, a block that no mode
// matches reads as Custom and is never written, and Alpha writes no block.

#include "Editor/Materials/MaterialBlendMode.h"

#include "Assets/MaterialAsset.h"
#include "Rendering/Materials/MaterialAlphaMode.h"
#include "Rendering/Materials/MaterialDocument.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

using namespace GameEngine;
using Editor::MaterialRows::ApplyBlendMode;
using Editor::MaterialRows::BlendModeFromName;
using Editor::MaterialRows::BlendModeName;
using Editor::MaterialRows::BlendModeOf;
using Editor::MaterialRows::MaterialBlendMode;

namespace
{
MaterialDocument BlendedDocument()
{
    MaterialDocument doc = MaterialDocument::CreateDefaultPBR("Flame");
    doc.alphaMode = MaterialAlphaMode::Blend;
    return doc;
}
} // namespace

TEST(MaterialBlendMode, EachModeWritesItsBlockAndReadsBackAsItself)
{
    for (const MaterialBlendMode mode : {MaterialBlendMode::Premultiplied, MaterialBlendMode::Additive})
    {
        MaterialDocument doc = BlendedDocument();
        ASSERT_TRUE(ApplyBlendMode(doc, mode)) << BlendModeName(mode);
        EXPECT_EQ(BlendModeOf(doc.blend), mode) << BlendModeName(mode);
        EXPECT_EQ(BlendModeFromName(BlendModeName(mode)), mode);
    }
}

TEST(MaterialBlendMode, AdditiveAddsTheColorByItsOpacityAndPremultipliedAddsItWhole)
{
    MaterialDocument doc = BlendedDocument();
    ApplyBlendMode(doc, MaterialBlendMode::Additive);
    const nlohmann::json additive = SerializeMaterialDocument(doc);
    EXPECT_EQ(additive.at("blend"), nlohmann::json({{"dstColor", "One"}}));

    ApplyBlendMode(doc, MaterialBlendMode::Premultiplied);
    const nlohmann::json premultiplied = SerializeMaterialDocument(doc);
    EXPECT_EQ(premultiplied.at("blend"), nlohmann::json({{"srcColor", "One"}}));
}

TEST(MaterialBlendMode, AlphaWritesNoBlock)
{
    MaterialDocument doc = BlendedDocument();
    ApplyBlendMode(doc, MaterialBlendMode::Additive);

    ASSERT_TRUE(ApplyBlendMode(doc, MaterialBlendMode::Alpha));

    EXPECT_FALSE(doc.blend.has_value());
    EXPECT_FALSE(SerializeMaterialDocument(doc).contains("blend"));
    EXPECT_EQ(BlendModeOf(std::nullopt), MaterialBlendMode::Alpha);
    EXPECT_EQ(BlendModeOf(MaterialBlendState{}), MaterialBlendMode::Alpha);
}

TEST(MaterialBlendMode, AnUnknownPairReadsCustomAndIsNeverWritten)
{
    MaterialDocument doc = BlendedDocument();
    const MaterialBlendState custom{MaterialBlendFactor::DstColor, MaterialBlendFactor::Zero};
    doc.blend = custom;

    EXPECT_EQ(BlendModeOf(doc.blend), MaterialBlendMode::Custom);
    EXPECT_FALSE(ApplyBlendMode(doc, MaterialBlendMode::Custom));
    EXPECT_EQ(doc.blend, custom);
}

TEST(MaterialBlendMode, AModeOnAnOpaqueMaterialSetsAlphaModeToBlend)
{
    MaterialDocument doc = MaterialDocument::CreateDefaultPBR("Opaque");
    ASSERT_EQ(doc.alphaMode, MaterialAlphaMode::Opaque);

    ASSERT_TRUE(ApplyBlendMode(doc, MaterialBlendMode::Alpha));

    EXPECT_EQ(doc.alphaMode, MaterialAlphaMode::Blend);
    EXPECT_FALSE(doc.blend.has_value());
}

TEST(MaterialBlendMode, TheModeTheMaterialHasChangesNothing)
{
    MaterialDocument doc = BlendedDocument();
    ApplyBlendMode(doc, MaterialBlendMode::Additive);
    const MaterialDocument before = doc;

    EXPECT_FALSE(ApplyBlendMode(doc, MaterialBlendMode::Additive));
    EXPECT_EQ(doc.blend, before.blend);
    EXPECT_FALSE(BlendModeFromName("Multiply").has_value());
}
