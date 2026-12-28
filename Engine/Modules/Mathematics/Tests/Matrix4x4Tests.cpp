#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"

#include <limits>

#include <gtest/gtest.h>

#include <limits>

using GameEngine::Mathematics::Matrix4x4;
using GameEngine::Mathematics::Vector3;

TEST(Matrix4x4Tests, FromColumnMajorReadsTranslationFromTheLastColumn)
{
    // Uniform scale 2, translation (5, 6, 7), column-major.
    const float columnMajor[16] = {
        2.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 2.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 2.0f, 0.0f,
        5.0f, 6.0f, 7.0f, 1.0f};
    const Vector3 p = Matrix4x4::FromColumnMajor(columnMajor).TransformPoint(Vector3(1.0f, 2.0f, 3.0f));
    EXPECT_FLOAT_EQ(p.x, 7.0f);
    EXPECT_FLOAT_EQ(p.y, 10.0f);
    EXPECT_FLOAT_EQ(p.z, 13.0f);
}

TEST(Matrix4x4Tests, FromBasisPutsTheBasisInTheFirstThreeColumnsAndTheTranslationInTheFourth)
{
    GameEngine::Mathematics::Matrix3x3 basis;
    basis[0] = glm::vec3(0.0f, 0.0f, -2.0f);
    basis[1] = glm::vec3(0.0f, 3.0f, 0.0f);
    basis[2] = glm::vec3(4.0f, 0.0f, 0.0f);
    const Matrix4x4 m = Matrix4x4::FromBasis(basis, Vector3(5.0f, 6.0f, 7.0f));
    const glm::mat4 expected(glm::vec4(0.0f, 0.0f, -2.0f, 0.0f), glm::vec4(0.0f, 3.0f, 0.0f, 0.0f),
                             glm::vec4(4.0f, 0.0f, 0.0f, 0.0f), glm::vec4(5.0f, 6.0f, 7.0f, 1.0f));
    EXPECT_TRUE(m.GetGLM() == expected);
}

// Two matrices are equal when every element is: a change in any one of the 16 makes them differ.
// A -0 element equals 0 and an infinity equals itself; a NaN element makes a matrix differ from itself.
TEST(Matrix4x4Tests, EqualityComparesEveryElement)
{
    const Matrix4x4 base = Matrix4x4::Translation(Vector3(5.0f, 6.0f, 7.0f));
    EXPECT_TRUE(base == Matrix4x4::Translation(Vector3(5.0f, 6.0f, 7.0f)));
    for (int element = 0; element < 16; ++element)
    {
        Matrix4x4 changed = base;
        changed.Data()[element] += 1.0f;
        EXPECT_FALSE(changed == base) << "element " << element;
    }
    Matrix4x4 negativeZero = base;
    negativeZero.Data()[1] = -0.0f;
    EXPECT_TRUE(negativeZero == base);
    Matrix4x4 infinite = base;
    infinite.Data()[1] = std::numeric_limits<float>::infinity();
    EXPECT_TRUE(infinite == infinite);
    Matrix4x4 notANumber = base;
    notANumber.Data()[1] = std::numeric_limits<float>::quiet_NaN();
    EXPECT_FALSE(notANumber == notANumber);
}

// Element (0, 0) is a0 * b0 + a4 * b1 + a8 * b2 + a12 * b3, fused from the left as Vector3::Dot is.
// (1 + 2^-12)^2 - (1 + 2^-11) is 2^-24 exactly, and 0 if the product rounds first.
TEST(Matrix4x4Tests, ColumnMajorMultiplyRoundsEachFusedProductOnce)
{
    float a[16] = {};
    float b[16] = {};
    a[0] = 0x1.001p0f;
    b[0] = 0x1.001p0f;
    a[4] = -0x1.002p0f;
    b[1] = 1.0f;
    float out[16] = {};
    GameEngine::Mathematics::MultiplyColumnMajor4x4(a, b, out);
    EXPECT_EQ(out[0], 0x1p-24f);
}

// A pose: finite values and a bottom row of 0, 0, 0, 1 within 1e-5. A zero scale is still a pose.
TEST(Matrix4x4Tests, IsAffineTakesRoundingAndAZeroScaleAndRefusesAProjectiveRowOrAValueThatIsNotFinite)
{
    using GameEngine::Mathematics::IsAffine;
    Matrix4x4 rounded = Matrix4x4::Identity();
    rounded[0][3] = 1e-6f;
    EXPECT_TRUE(IsAffine(rounded));
    EXPECT_TRUE(IsAffine(GameEngine::Mathematics::MakeScale(Vector3(0.0f, 0.0f, 0.0f))));

    Matrix4x4 projective = Matrix4x4::Identity();
    projective[3][3] = 1.0f + 1e-4f;
    EXPECT_FALSE(IsAffine(projective));
    Matrix4x4 notANumber = Matrix4x4::Identity();
    notANumber[3][0] = std::numeric_limits<float>::quiet_NaN();
    EXPECT_FALSE(IsAffine(notANumber));
    Matrix4x4 infinite = Matrix4x4::Identity();
    infinite[1][1] = std::numeric_limits<float>::infinity();
    EXPECT_FALSE(IsAffine(infinite));
}

// The bottom row alone: a value that is not finite above it does not count, and a NaN in it fails.
TEST(Matrix4x4Tests, HasAffineBottomRowReadsOnlyTheBottomRow)
{
    using GameEngine::Mathematics::HasAffineBottomRow;
    Matrix4x4 notANumberAbove = Matrix4x4::Identity();
    notANumberAbove[3][0] = std::numeric_limits<float>::quiet_NaN();
    EXPECT_TRUE(HasAffineBottomRow(notANumberAbove));
    Matrix4x4 notANumberInTheRow = Matrix4x4::Identity();
    notANumberInTheRow[2][3] = std::numeric_limits<float>::quiet_NaN();
    EXPECT_FALSE(HasAffineBottomRow(notANumberInTheRow));
    Matrix4x4 projective = Matrix4x4::Identity();
    projective[3][3] = 1.0f + 1e-4f;
    EXPECT_FALSE(HasAffineBottomRow(projective));
}

// The same bits, not the same values: -0 differs from 0, and a NaN equals a copy of itself.
TEST(Matrix4x4Tests, SameBitsComparesBitsAndNotValues)
{
    using GameEngine::Mathematics::SameBits;
    Matrix4x4 signedZero = Matrix4x4::Identity();
    signedZero[3][0] = -0.0f;
    EXPECT_FALSE(SameBits(signedZero, Matrix4x4::Identity()));
    Matrix4x4 notANumber = Matrix4x4::Identity();
    notANumber[1][2] = std::numeric_limits<float>::quiet_NaN();
    const Matrix4x4 copy = notANumber;
    EXPECT_TRUE(SameBits(notANumber, copy));
}
