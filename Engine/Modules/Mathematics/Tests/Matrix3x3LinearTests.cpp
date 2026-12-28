#include "Mathematics/MatrixOps.h"

#include "Mathematics/Angle.h"

#include <gtest/gtest.h>

#include <cmath>
#include <limits>

using namespace GameEngine::Mathematics;

namespace
{
constexpr float kTolerance = 1e-5f;

void ExpectVector(const Vector3& v, float x, float y, float z)
{
    EXPECT_NEAR(v.x, x, kTolerance);
    EXPECT_NEAR(v.y, y, kTolerance);
    EXPECT_NEAR(v.z, z, kTolerance);
}

// The rows of the Bradford cone response matrix (Lam 1985), a dense matrix with no symmetry.
Matrix3x3 Bradford()
{
    return Matrix3x3::FromRows(Vector3(0.8951f, 0.2664f, -0.1614f), Vector3(-0.7502f, 1.7135f, 0.0367f),
                               Vector3(0.0389f, -0.0685f, 1.0296f));
}

// A turn of `degrees` about `axis` times `scale`, composed in float: column i is axis i of the turn times scale i.
Matrix3x3 TurnTimesScale(const Vector3& axis, float degrees, const Vector3& scale)
{
    const glm::mat3 turn = glm::mat3_cast(Quaternion::FromAxisAngle(axis, ToRadians(degrees)).GetGLM());
    return Matrix3x3(glm::mat3(turn[0] * scale.x, turn[1] * scale.y, turn[2] * scale.z));
}

// A basis whose columns `first` and `second` are `firstLength` and `secondLength` long and have an angle with the
// cosine `cosine`; the third column is a unit column perpendicular to both.
Matrix3x3 TwoColumnsAtCosine(int first, int second, double cosine, float firstLength, float secondLength)
{
    glm::mat3 basis(0.0f);
    basis[first] = glm::vec3(firstLength, 0.0f, 0.0f);
    basis[second] = glm::vec3(glm::dvec3(cosine, std::sqrt(1.0 - cosine * cosine), 0.0) * double(secondLength));
    basis[3 - first - second] = glm::vec3(0.0f, 0.0f, 1.0f);
    return Matrix3x3(basis);
}
} // namespace

// Each vector becomes a row: the matrix times a unit vector reads one column, so entry (row, column)
// is the row vector's component. operator[] takes a column, so m[0][1] is row 1, column 0.
TEST(Matrix3x3LinearTests, FromRowsPutsEachVectorInItsRow)
{
    const Matrix3x3 m = Matrix3x3::FromRows(Vector3(1.0f, 2.0f, 3.0f), Vector3(4.0f, 5.0f, 6.0f), Vector3(7.0f, 8.0f, 9.0f));
    ExpectVector(m.Transform(Vector3(1.0f, 0.0f, 0.0f)), 1.0f, 4.0f, 7.0f);
    ExpectVector(m.Transform(Vector3(0.0f, 0.0f, 1.0f)), 3.0f, 6.0f, 9.0f);
    EXPECT_FLOAT_EQ(m[0][1], 4.0f);
}

// Transform is the matrix times a column vector: each component is one row's dot product.
TEST(Matrix3x3LinearTests, TransformTakesEachRowsDotProduct)
{
    const Vector3 v(0.25f, -2.0f, 3.0f);
    ExpectVector(Bradford().Transform(v), 0.8951f * 0.25f - 0.2664f * 2.0f - 0.1614f * 3.0f,
                 -0.7502f * 0.25f - 1.7135f * 2.0f + 0.0367f * 3.0f, 0.0389f * 0.25f + 0.0685f * 2.0f + 1.0296f * 3.0f);
}

// The inverse undoes the map from both sides; a singular matrix gives entries that are not finite.
TEST(Matrix3x3LinearTests, TheInverseUndoesTheLinearMap)
{
    const Matrix3x3 m = Bradford();
    const Matrix3x3 inverse = Inverse(m);
    const Vector3 v(0.3f, 1.2f, -0.7f);
    ExpectVector(inverse.Transform(m.Transform(v)), v.x, v.y, v.z);
    ExpectVector(m.Transform(inverse.Transform(v)), v.x, v.y, v.z);

    const Matrix3x3 singular =
        Matrix3x3::FromRows(Vector3(1.0f, 2.0f, 3.0f), Vector3(2.0f, 4.0f, 6.0f), Vector3(0.0f, 1.0f, 0.0f));
    EXPECT_FALSE(std::isfinite(Inverse(singular)[0][0]));
}

namespace
{
// A turn about Z by `radians`.
Matrix3x3 TurnZ(float radians)
{
    const float cosine = std::cos(radians);
    const float sine = std::sin(radians);
    return Matrix3x3::FromRows(Vector3(cosine, -sine, 0.0f), Vector3(sine, cosine, 0.0f), Vector3(0.0f, 0.0f, 1.0f));
}

// A symmetric stretch with an off-axis part: its first column does not point along X.
Matrix3x3 OffAxisStretch()
{
    return Matrix3x3::FromRows(Vector3(2.0f, 0.5f, 0.0f), Vector3(0.5f, 1.0f, 0.0f), Vector3(0.0f, 0.0f, 1.5f));
}

void ExpectMatrix(const Matrix3x3& actual, const Matrix3x3& expected)
{
    for (int column = 0; column < 3; ++column)
        for (int row = 0; row < 3; ++row)
            EXPECT_NEAR(actual[column][row], expected[column][row], kTolerance) << "column " << column << " row " << row;
}
} // namespace

// The rotation of a turned off-axis stretch is the turn: the stretch's off-axis part turns nothing.
TEST(Matrix3x3LinearTests, ThePolarRotationOfAStretchedTurnIsTheTurn)
{
    const Matrix3x3 turn = TurnZ(0.3f);
    ExpectMatrix(PolarDecompose(turn * OffAxisStretch()), turn);
}

// A mirroring matrix gives a mirroring rotation: det(rotation) = -1.
TEST(Matrix3x3LinearTests, ThePolarRotationOfAMirrorMirrors)
{
    const Matrix3x3 mirror = Matrix3x3::FromRows(Vector3(-1.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f),
                                                 Vector3(0.0f, 0.0f, 1.0f));
    const Matrix3x3 rotation = PolarDecompose(TurnZ(0.3f) * mirror * OffAxisStretch());
    EXPECT_NEAR(glm::determinant(rotation.GetGLM()), -1.0f, kTolerance);
    ExpectMatrix(rotation, TurnZ(0.3f) * mirror);
}

// A singular matrix has no closest rotation: the result is the identity.
TEST(Matrix3x3LinearTests, ASingularMatrixDecomposesToTheIdentityRotation)
{
    const Matrix3x3 flat = Matrix3x3::FromRows(Vector3(1.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f),
                                               Vector3(0.0f, 0.0f, 0.0f));
    ExpectMatrix(PolarDecompose(flat), Matrix3x3::Identity());
}

// A turn times an unequal scale that float arithmetic composes is a rotation times a scale at several angles, at large
// and small scales, with a mirror and with a zero scale.
TEST(Matrix3x3LinearTests, ATurnTimesAScaleComposedInFloatIsARotationTimesAScale)
{
    const Vector3 axes[] = {{0.0f, 0.0f, 1.0f}, {1.0f, 0.0f, 0.0f}, {0.26726124f, 0.53452248f, 0.80178373f}};
    const float anglesDegrees[] = {17.0f, 45.0f, 90.0f, 133.0f, 271.0f};
    const Vector3 scales[] = {{3.0f, 0.5f, 1.25f},
                              {4000.0f, 0.002f, 25.0f},
                              {0.003f, 0.0005f, 0.02f},
                              {-2.0f, 1.0f, 1.0f},
                              {0.0f, 1.0f, 1.0f}};
    for (const Vector3& axis : axes)
    {
        for (const float angle : anglesDegrees)
        {
            for (const Vector3& scale : scales)
            {
                EXPECT_TRUE(IsRotationTimesScale(TurnTimesScale(axis, angle, scale)))
                    << "axis (" << axis.x << ", " << axis.y << ", " << axis.z << "), " << angle << " degrees, scale ("
                    << scale.x << ", " << scale.y << ", " << scale.z << ")";
            }
        }
    }
}

// Each pair of columns is held to the tolerance that the scene file format documents (1e-5 as a cosine,
// docs/scripting/transform-hierarchy.mdx), on both sides of it, at any column length.
TEST(Matrix3x3LinearTests, TheDocumentedToleranceHoldsForEachPairAtAnyLength)
{
    constexpr double kDocumentedTolerance = 1e-5;
    const int pairs[3][2] = {{0, 1}, {0, 2}, {1, 2}};
    const float lengths[3][2] = {{1.0f, 1.0f}, {4000.0f, 0.002f}, {0.003f, 0.0005f}};
    for (const auto& pair : pairs)
    {
        for (const auto& length : lengths)
        {
            SCOPED_TRACE(testing::Message() << "columns " << pair[0] << " and " << pair[1] << ", lengths " << length[0]
                                            << " and " << length[1]);
            EXPECT_TRUE(IsRotationTimesScale(
                TwoColumnsAtCosine(pair[0], pair[1], 0.9 * kDocumentedTolerance, length[0], length[1])));
            EXPECT_FALSE(IsRotationTimesScale(
                TwoColumnsAtCosine(pair[0], pair[1], 1.1 * kDocumentedTolerance, length[0], length[1])));
        }
    }
}

// A scale (2, 1, 1) times a turn of 45 degrees about +Z (a model's mesh node under a scaled parent) is a shear, and a
// value that is not finite is not a rotation times a scale.
TEST(Matrix3x3LinearTests, AShearOrAValueThatIsNotFiniteIsNotARotationTimesAScale)
{
    const glm::mat3 parentScale(glm::vec3(2.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f), glm::vec3(0.0f, 0.0f, 1.0f));
    const Matrix3x3 turn = TurnTimesScale({0.0f, 0.0f, 1.0f}, 45.0f, {1.0f, 1.0f, 1.0f});
    EXPECT_FALSE(IsRotationTimesScale(Matrix3x3(parentScale * turn.GetGLM())));

    Matrix3x3 notFinite = Matrix3x3::Identity();
    notFinite[1].z = std::numeric_limits<float>::quiet_NaN();
    EXPECT_FALSE(IsRotationTimesScale(notFinite));
    notFinite[1].z = std::numeric_limits<float>::infinity();
    EXPECT_FALSE(IsRotationTimesScale(notFinite));
}
