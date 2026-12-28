// An FBX texture's UV transform as the importer reads it: the point of the picture that a corner
// of a quad reads through its stored UV and its material's transform is the point that the FBX
// file gives, with V up from the picture's bottom edge.

#include <gtest/gtest.h>

#include "Assets/FbxLoaderOptions.h"
#include "Assets/ModelAsset.h"
#include "AssetCore/GUID.h"
#include "ModelAssetFbxTestAccess.h"

#include <array>
#include <cmath>
#include <cstring>
#include <string_view>

namespace
{

// One quad, (0,0) to (1,1) in X and Y, with UV equal to its position. Each material has a picture
// whose texture has one UV transform. FBX reads a texture point t = M * uv with V up, where M is
// the inverse of Translation * Rotation * Scaling. A corner reads the picture at (t.u, 1 - t.v)
// from its top left corner.
constexpr std::string_view kQuadWithTransforms = R"(; FBX 7.5.0 project file
FBXHeaderExtension:  {
	FBXHeaderVersion: 1003
	FBXVersion: 7500
}
GlobalSettings:  {
	Version: 1000
	Properties70:  {
		P: "UpAxis", "int", "Integer", "",1
		P: "UpAxisSign", "int", "Integer", "",1
		P: "FrontAxis", "int", "Integer", "",2
		P: "FrontAxisSign", "int", "Integer", "",1
		P: "CoordAxis", "int", "Integer", "",0
		P: "CoordAxisSign", "int", "Integer", "",1
		P: "UnitScaleFactor", "double", "Number", "",100
		P: "OriginalUnitScaleFactor", "double", "Number", "",100
	}
}
Objects:  {
	Geometry: 3000, "Geometry::Quad", "Mesh" {
		Vertices: *12 {
			a: 0,0,0,1,0,0,1,1,0,0,1,0
		}
		PolygonVertexIndex: *4 {
			a: 0,1,2,-4
		}
		GeometryVersion: 124
		LayerElementUV: 0 {
			Version: 101
			Name: "UVMap"
			MappingInformationType: "ByPolygonVertex"
			ReferenceInformationType: "IndexToDirect"
			UV: *8 {
				a: 0,0,1,0,1,1,0,1
			}
			UVIndex: *4 {
				a: 0,1,2,3
			}
		}
		Layer: 0 {
			Version: 100
			LayerElement:  {
				Type: "LayerElementUV"
				TypedIndex: 0
			}
		}
	}
	Model: 2000, "Model::Quad", "Mesh" {
		Version: 232
	}
	Material: 101, "Material::OffsetV", "" {
		Version: 102
		ShadingModel: "phong"
	}
	Material: 103, "Material::Turn", "" {
		Version: 102
		ShadingModel: "phong"
	}
	Material: 104, "Material::All", "" {
		Version: 102
		ShadingModel: "phong"
	}
	Texture: 301, "Texture::OffsetV", "" {
		Type: "TextureVideoClip"
		Properties70:  {
			P: "Translation", "Vector", "", "A",0,0.25,0
		}
		FileName: "picture.png"
		RelativeFilename: "picture.png"
	}
	Texture: 303, "Texture::Turn", "" {
		Type: "TextureVideoClip"
		Properties70:  {
			P: "Rotation", "Vector", "", "A",0,0,30
		}
		FileName: "picture.png"
		RelativeFilename: "picture.png"
	}
	Texture: 304, "Texture::All", "" {
		Type: "TextureVideoClip"
		Properties70:  {
			P: "Translation", "Vector", "", "A",0.25,0.25,0
			P: "Rotation", "Vector", "", "A",0,0,30
			P: "Scaling", "Vector", "", "A",1,0.5,1
		}
		FileName: "picture.png"
		RelativeFilename: "picture.png"
	}
	Video: 400, "Video::Picture", "Clip" {
		Type: "Clip"
		FileName: "picture.png"
		RelativeFilename: "picture.png"
		Content: , "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGAWjR9awAAAABJRU5ErkJggg=="
	}
}
Connections:  {
	C: "OO",2000,0
	C: "OO",3000,2000
	C: "OO",101,2000
	C: "OP",301,101, "DiffuseColor"
	C: "OP",303,103, "DiffuseColor"
	C: "OP",304,104, "DiffuseColor"
	C: "OO",400,301
	C: "OO",400,303
	C: "OO",400,304
}
)";

struct PicturePoint
{
    float X = 0.0f; // from the left edge
    float Y = 0.0f; // from the top edge
};

// The quad's corners at the file's UV (0,0) and (1,0), and each material's diffuse transform.
struct ImportedQuad
{
    const GameEngine::Vertex* CornerOrigin = nullptr;
    const GameEngine::Vertex* CornerUEnd = nullptr;
    GameEngine::ModelAsset Asset{GameEngine::GUID::Generate(), "quad.fbx"};
};

// The corners are found by position: (0,0,0) and (1,0,0) in the file, X mirrored and scaled by the import.
void ImportQuad(ImportedQuad& quad)
{
    GameEngine::Vector<GameEngine::uint8> bytes(kQuadWithTransforms.size());
    std::memcpy(bytes.data(), kQuadWithTransforms.data(), bytes.size());
    ASSERT_TRUE(GameEngine::ModelAssetFbxTestAccess::Load(quad.Asset, bytes, GameEngine::FbxLoaderOptions{}));
    ASSERT_EQ(quad.Asset.GetMeshCount(), 1u);
    for (const GameEngine::Vertex& vertex : quad.Asset.GetMesh(0).Vertices)
    {
        if (std::fabs(vertex.Position[1]) > 1.0e-6f)
            continue;
        if (std::fabs(vertex.Position[0]) < 1.0e-6f)
            quad.CornerOrigin = &vertex;
        else
            quad.CornerUEnd = &vertex;
    }
    ASSERT_NE(quad.CornerOrigin, nullptr);
    ASSERT_NE(quad.CornerUEnd, nullptr);
}

const std::array<float, 8>* DiffuseTransform(const GameEngine::ModelAsset& asset, std::string_view name)
{
    for (const GameEngine::ImportedMaterialData& material : asset.GetMaterials())
        if (material.Name == name)
            return &material.DiffuseTextureTransform;
    return nullptr;
}

// The shader's affine on a stored UV: rows [a b c 0 | d e f 0].
PicturePoint ReadPoint(const std::array<float, 8>& st, const GameEngine::Vertex& vertex)
{
    const float u = vertex.TexCoords[0];
    const float v = vertex.TexCoords[1];
    return {st[0] * u + st[1] * v + st[2], st[4] * u + st[5] * v + st[6]};
}

void ExpectCornersRead(std::string_view material, PicturePoint origin, PicturePoint uEnd)
{
    ImportedQuad quad;
    ASSERT_NO_FATAL_FAILURE(ImportQuad(quad));
    const std::array<float, 8>* st = DiffuseTransform(quad.Asset, material);
    ASSERT_NE(st, nullptr) << material;
    const PicturePoint readOrigin = ReadPoint(*st, *quad.CornerOrigin);
    const PicturePoint readUEnd = ReadPoint(*st, *quad.CornerUEnd);
    EXPECT_NEAR(readOrigin.X, origin.X, 1.0e-5f) << material;
    EXPECT_NEAR(readOrigin.Y, origin.Y, 1.0e-5f) << material;
    EXPECT_NEAR(readUEnd.X, uEnd.X, 1.0e-5f) << material;
    EXPECT_NEAR(readUEnd.Y, uEnd.Y, 1.0e-5f) << material;
}

} // namespace

// Translation 0.25 in V: t = uv - (0, 0.25), so the bottom edge (v = 0) reads 0.25 below the
// picture's bottom edge, at Y = 1.25 from the top.
TEST(FbxTextureTransform, AnOffsetInVMovesThePictureAsTheFileDoes)
{
    ExpectCornersRead("OffsetV", {0.0f, 1.25f}, {1.0f, 1.25f});
}

// Rotation 30 degrees about Z: t = (cos30 u + sin30 v, -sin30 u + cos30 v). The corner (1,0)
// reads t = (0.866025, -0.5), at Y = 1.5 from the top; the corner (0,0) reads the bottom left.
TEST(FbxTextureTransform, ATurnTurnsThePictureAsTheFileDoes)
{
    ExpectCornersRead("Turn", {0.0f, 1.0f}, {0.866025f, 1.5f});
}

// Translation (0.25, 0.25), rotation 30 degrees, scaling 0.5 in V: t = S^-1 R^-1 (uv - T).
// (0,0): t = (-0.341506, -0.183013); (1,0): t = (0.524519, -1.183013).
TEST(FbxTextureTransform, AnOffsetTurnAndTilingTogetherReadAsTheFileDoes)
{
    ExpectCornersRead("All", {-0.341506f, 1.183013f}, {0.524519f, 2.183013f});
}
