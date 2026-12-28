// The far form's bake on a real device (designs/rendering/far-representation.md, 3b to 3e): a masked
// card drawn through the surface capture shape from every frame, read back through the render graph,
// finished on the job system and written as a .gefar file.

#include "FarRepresentationGpuTestFixture.h"

#include "Engine/Rendering/DirectionalShadowProjectSettings.h"
#include "Engine/Rendering/FarRepresentation/FarMatchRun.h"

namespace GameEngine::Engine::Renderer
{
// A pending bind of a texture to a material, as a load in flight leaves one, held and released by hand,
// so the bake's readiness gate meets a texture that is still binding without any timing.
struct FarRepresentationTestAccess
{
    static void HoldBinding(TextureService& service, const GUID& material, const GUID& texture)
    {
        std::lock_guard lock(service.m_PendingTexturesMutex);
        service.m_PendingTextureBinds.push_back({material, HashStringId("albedoMap"), texture});
    }
    static void ReleaseBinding(TextureService& service, const GUID& material)
    {
        std::lock_guard lock(service.m_PendingTexturesMutex);
        std::erase_if(service.m_PendingTextureBinds,
                      [&material](const auto& bind) { return bind.MaterialGuid == material; });
    }
    // The bindless slots that the texture service holds for `texture`, over every view of it.
    static std::size_t BindlessSlotsOf(TextureService& service, Rendering::TextureHandle texture)
    {
        std::lock_guard lock(service.m_BindlessMutex);
        return static_cast<std::size_t>(std::count_if(service.m_BindlessTextureIndexCache.begin(),
                                                      service.m_BindlessTextureIndexCache.end(),
                                                      [&texture](const auto& entry)
                                                      { return entry.first.textureId == texture.id; }));
    }
    // The draw of the resident far form `identity`; null while it is not resident.
    static const FarFormRenderFeature::Draw* DrawOf(const FarFormRenderFeature& feature, uint64 identity)
    {
        return feature.FindDraw(identity);
    }
    // The draw far material that the feature holds for `identity`; null when it holds none.
    static const FarFormMaterial* MaterialOf(const FarFormRenderFeature& feature, uint64 identity)
    {
        const std::unique_ptr<FarFormMaterial>* material = feature.m_Materials.Find(identity);
        return material ? material->get() : nullptr;
    }
};
} // namespace GameEngine::Engine::Renderer

using namespace FarRepresentationGpuTesting;

// Two bakes write the same bytes, the match check's record included: the card's request names a switch size whose
// ladder is above the floor, so the check runs.
TEST_F(FarRepresentationGpu, TwoBakesOfOneFarFormWriteTheSameBytes)
{
    constexpr float kCheckedSwitchSizePx = 40.0f;
    const GUID material = RegisterCardMaterial(1.0f);
    FarRepresentationBaker baker(*m_Services, nullptr);
    FarBakeRequest first = MakeRequest(material, s_Workspace / "first.gefar");
    first.SwitchSizePx = kCheckedSwitchSizePx;
    FarBakeRequest second = first;
    second.Output = s_Workspace / "second.gefar";

    baker.Request(first);
    RunFrames(baker, material, kFullBakeBudget);
    ASSERT_EQ(baker.GetState(m_Model, first.Combination), FarBakeState::Baked)
        << baker.GetFailure(m_Model, first.Combination);
    baker.Request(second);
    RunFrames(baker, material, kFullBakeBudget);
    ASSERT_EQ(baker.GetState(m_Model, second.Combination), FarBakeState::Baked);

    const std::vector<char> firstBytes = FileBytes(first.Output);
    ASSERT_FALSE(firstBytes.empty());
    EXPECT_EQ(firstBytes, FileBytes(second.Output)) << "one device and driver must bake the same bytes";
    FarFormFile file;
    ASSERT_EQ(ReadFarFormFile(first.Output, m_Model, first.Combination, &first.Key, file), FarFormStatus::Hit);
    EXPECT_EQ(file.Match.Sizes.size(), FarMatchLadder(kCheckedSwitchSizePx, kFarMatchLadder).size())
        << "the file holds the record of every size of the ladder";
}

TEST_F(FarRepresentationGpu, TheBakeShowsTheCardFromTheFrameThatFacesIt)
{
    const GUID material = RegisterCardMaterial(1.0f);
    FarRepresentationBaker baker(*m_Services, nullptr);
    const fs::path output = s_Workspace / "card.gefar";
    const FarBakeRequest request = MakeRequest(material, output);
    baker.Request(request);
    RunFrames(baker, material);
    ASSERT_EQ(baker.GetState(m_Model, request.Combination), FarBakeState::Baked)
        << baker.GetFailure(m_Model, request.Combination);

    FarFormFile file;
    ASSERT_EQ(ReadFarFormFile(output, m_Model, request.Combination, &request.Key, file), FarFormStatus::Hit);
    const uint32 side = file.Layout.FrameCount * file.Layout.FrameSize;
    std::vector<uint8> rgba;
    ASSERT_TRUE(DecodeBlockPayloadRGBA8(::GameEngine::TextureFormat::BC7, side, side, file.Maps.Map0[0].data(),
                                        file.Maps.Map0[0].size(), rgba));
    // The card faces -Z; the eye of frame (0, 0) lies near -Z (the octahedral corners), so the frame's
    // center shows the card, covered.
    const uint32 center = file.Layout.FrameSize / 2u;
    EXPECT_GE(rgba[(center * side + center) * 4u + 3u], 128u) << "the card's front is not covered";
    // The card's base color (0.2, 0.5, 0.1), linear, is stored sRGB-encoded: about (124, 188, 89).
    EXPECT_NEAR(rgba[(center * side + center) * 4u + 0u], 124, 12) << "the base color did not reach the bake";
    EXPECT_NEAR(rgba[(center * side + center) * 4u + 1u], 188, 12);
    EXPECT_NEAR(rgba[(center * side + center) * 4u + 2u], 89, 12);
    // The eye of the frame at the grid's center lies near +Z, behind the double-sided card: covered too.
    const uint32 middle = (file.Layout.FrameCount / 2u) * file.Layout.FrameSize + center;
    EXPECT_GE(rgba[(middle * side + middle) * 4u + 3u], 128u) << "the card's back is not covered";
}

// A two-sided card seen from either side: each covered texel stores a mean normal that faces the eye of its frame, in
// the frame's axes (+z toward the eye): x and y in map 1 R and G, z in map 2 G. The card is the engine's quad, whose
// normal (+Y) agrees with its winding, as an imported leaf card's does. Frames that see the card edge-on are skipped.
TEST_F(FarRepresentationGpu, TheBakeOfATwoSidedCardStoresANormalTowardTheEyeOfEachFrame)
{
    constexpr float kOffPlane = 0.25f; // |eye direction . card normal| below this: the frame sees the card edge-on
    const Mathematics::Vector3 cardNormal(0.0f, 1.0f, 0.0f);
    MeshGPURegistry& registry = m_Services->GetMeshGPURegistry();
    ASSERT_TRUE(registry.UnregisterSubmesh({m_Model, 0u}));
    ASSERT_TRUE(registry.RegisterSubmesh({m_Model, 0u}, PrimitiveGenerator::GeneratePlaneSpriteUv()).IsValid());
    const GUID material = RegisterCardMaterial(1.0f);
    FarRepresentationBaker baker(*m_Services, nullptr);
    const FarBakeRequest request = MakeRequest(material, s_Workspace / "card-normal.gefar");
    baker.Request(request);
    RunFrames(baker, material);
    ASSERT_EQ(baker.GetState(m_Model, request.Combination), FarBakeState::Baked)
        << baker.GetFailure(m_Model, request.Combination);

    FarFormFile file;
    ASSERT_EQ(ReadFarFormFile(request.Output, m_Model, request.Combination, &request.Key, file), FarFormStatus::Hit);
    const uint32 size = file.Layout.FrameSize;
    const uint32 side = file.Layout.FrameCount * size;
    std::vector<uint8> coverage, normals;
    ASSERT_TRUE(DecodeBlockPayloadRGBA8(::GameEngine::TextureFormat::BC7, side, side, file.Maps.Map0[0].data(),
                                        file.Maps.Map0[0].size(), coverage));
    ASSERT_TRUE(DecodeBlockPayloadRGBA8(::GameEngine::TextureFormat::BC7, side, side, file.Maps.Map1[0].data(),
                                        file.Maps.Map1[0].size(), normals));
    std::vector<uint8> occlusionMeanZ;
    ASSERT_TRUE(DecodeBlockPayloadRGBA8(::GameEngine::TextureFormat::BC5, side, side, file.Maps.Map2[0].data(),
                                        file.Maps.Map2[0].size(), occlusionMeanZ));
    uint32 judgedFront = 0, judgedBack = 0, away = 0;
    for (uint32 row = 0; row < file.Layout.FrameCount; ++row)
        for (uint32 column = 0; column < file.Layout.FrameCount; ++column)
        {
            const Mathematics::Vector3 eye = FarFrameDirection(column, row, file.Layout.FrameCount);
            const float facing = Mathematics::Vector3::Dot(eye, cardNormal);
            if (std::fabs(facing) < kOffPlane)
                continue;
            const uint32 awayBeforeFrame = away;
            for (uint32 y = row * size; y < (row + 1u) * size; ++y)
                for (uint32 x = column * size; x < (column + 1u) * size; ++x)
                {
                    const std::size_t texel = (static_cast<std::size_t>(y) * side + x) * 4u;
                    if (coverage[texel + 3u] < 128u)
                        continue;
                    ++(facing > 0.0f ? judgedFront : judgedBack);
                    const Mathematics::Vector3 frameNormal(normals[texel] / 127.5f - 1.0f,
                                                           normals[texel + 1u] / 127.5f - 1.0f,
                                                           occlusionMeanZ[texel + 1u] / 127.5f - 1.0f);
                    const FarFrameAxes axes = FarFrameAxesFor(eye);
                    const Mathematics::Vector3 stored =
                        axes.Right * frameNormal.x + axes.Up * frameNormal.y - axes.Forward * frameNormal.z;
                    if (Mathematics::Vector3::Dot(stored, eye) > 0.0f)
                        continue;
                    if (away++ > awayBeforeFrame)
                        continue; // one line per frame: its first texel that faces away
                    ADD_FAILURE() << std::format("frame ({}, {}) texel ({}, {}): stored normal ({:.3f}, {:.3f}, {:.3f}), "
                                                 "direction to the eye ({:.3f}, {:.3f}, {:.3f})",
                                                 column, row, x - column * size, y - row * size, stored.x, stored.y,
                                                 stored.z, eye.x, eye.y, eye.z);
                }
        }
    EXPECT_GT(judgedFront, 0u) << "no covered texel in a frame that sees the card's front";
    EXPECT_GT(judgedBack, 0u) << "no covered texel in a frame that sees the card's back";
    EXPECT_EQ(away, 0u) << "of " << judgedFront + judgedBack << " covered texels, " << away
                        << " store a normal that faces away from the eye of their frame";
}

// A card whose occlusion map is 0.25 everywhere: the far form stores that occlusion in map 2, at the frame that faces
// the card, within the step of its encode.
TEST_F(FarRepresentationGpu, TheBakeStoresTheMaterialsOcclusion)
{
    // No default of the material is 0.25, and the roughness differs from it, so a read of another channel fails.
    constexpr uint8 kOcclusion = 64;
    constexpr float kRoughness = 0.85f;
    constexpr uint32 kSide = 16;
    const std::vector<uint8> gray(kSide * kSide * 4u, kOcclusion);
    const GUID occlusion = RegisterPngTexture(Image::EncodePng(gray, kSide, kSide));
    ASSERT_FALSE(occlusion.IsNull());
    MaterialDocument document = CardDocument(1.0f);
    document.properties["roughness"] = kRoughness;
    document.textures["aoMap"] = occlusion.ToString();
    const GUID material = RegisterMaterial(document);
    FarRepresentationBaker baker(*m_Services, nullptr);
    const FarBakeRequest request = MakeRequest(material, s_Workspace / "occlusion.gefar");
    baker.Request(request);
    RunFrames(baker, material);
    ASSERT_EQ(baker.GetState(m_Model, request.Combination), FarBakeState::Baked)
        << baker.GetFailure(m_Model, request.Combination);

    FarFormFile file;
    ASSERT_EQ(ReadFarFormFile(request.Output, m_Model, request.Combination, &request.Key, file), FarFormStatus::Hit);
    ASSERT_EQ(file.Maps.Map2.size(), file.Layout.MipCount);
    const uint32 side = file.Layout.FrameCount * file.Layout.FrameSize;
    std::vector<uint8> rgba;
    ASSERT_TRUE(DecodeBlockPayloadRGBA8(::GameEngine::TextureFormat::BC5, side, side, file.Maps.Map2[0].data(),
                                        file.Maps.Map2[0].size(), rgba));
    // The frame (0, 0) shows the card's front at its center (TheBakeShowsTheCardFromTheFrameThatFacesIt).
    const uint32 center = file.Layout.FrameSize / 2u;
    EXPECT_NEAR(rgba[(center * side + center) * 4u + 0u], kOcclusion, 3) << "the bake lost the occlusion";
}

TEST_F(FarRepresentationGpu, NothingIsDrawnBeforeTheCaptureVariantIsResident)
{
    const GUID material = RegisterCardMaterial(1.0f);
    FarRepresentationBaker baker(*m_Services, nullptr);
    const FarBakeRequest request = MakeRequest(material, s_Workspace / "cold.gefar");
    baker.Request(request);
    const std::vector<FarBakeState> states = RunFrames(baker, material);
    ASSERT_FALSE(states.empty());
    EXPECT_EQ(states.front(), FarBakeState::WaitingForVariants) << "the first frame found a variant it never asked for";
    ASSERT_EQ(baker.GetState(m_Model, request.Combination), FarBakeState::Baked);
    EXPECT_EQ(baker.GetTimings(m_Model, request.Combination).Frames, request.Layout.FrameCount)
        << "a strip drawn from a cold variant was drawn again";
}

TEST_F(FarRepresentationGpu, ARepeatedRequestGivesOneBake)
{
    const GUID material = RegisterCardMaterial(1.0f);
    FarRepresentationBaker baker(*m_Services, nullptr);
    const FarBakeRequest request = MakeRequest(material, s_Workspace / "repeated.gefar");
    baker.Request(request);
    baker.Request(request);
    RunFrames(baker, material);
    ASSERT_EQ(baker.GetState(m_Model, request.Combination), FarBakeState::Baked);
    EXPECT_EQ(baker.GetTimings(m_Model, request.Combination).Frames, request.Layout.FrameCount);
}

// The record starts at the request's acceptance, not at the first strip: the phases, each the span between
// two time points of one clock, add up to the total, and the finish's parts add up to the finish.
TEST_F(FarRepresentationGpu, TheBakesPhasesAddUpToItsTotalFromAcceptance)
{
    constexpr double kRoundingMs = 1.0e-3;
    const GUID material = RegisterCardMaterial(1.0f);
    FarRepresentationBaker baker(*m_Services, nullptr);
    const FarBakeRequest request = MakeRequest(material, s_Workspace / "phases.gefar");
    baker.Request(request);
    RunFrames(baker, material);
    ASSERT_EQ(baker.GetState(m_Model, request.Combination), FarBakeState::Baked)
        << baker.GetFailure(m_Model, request.Combination);

    const FarBakeTimings record = baker.GetTimings(m_Model, request.Combination);
    EXPECT_NEAR(record.QueueMs + record.GateMs + record.StripsMs + record.FinishMs + record.CheckMs + record.WriteMs +
                    record.HandOffMs,
                record.TotalMs, kRoundingMs);
    EXPECT_NEAR(record.AssembleMs + record.EncodeMs, record.FinishMs, kRoundingMs);
    EXPECT_GT(record.GateMs, 0.0);
    EXPECT_GT(record.StripsMs, 0.0);
    EXPECT_GT(record.ReadbackMs, 0.0);
    EXPECT_GT(record.ResolveMs, 0.0);
    EXPECT_GT(record.EncodeMs, 0.0);
    EXPECT_GE(record.AssembleMs, 0.0);
}

// The baker hands the finish's encode to the workers it is given: a layout whose level 0 atlas (512 texels)
// holds 32 bands of the cook's size spreads across them, and writes the bytes of a bake without workers. The
// helpers share the engine's pool with the finish job, as in the editor.
TEST_F(FarRepresentationGpu, TheFinishEncodesOnTheBakersWorkersAndWritesTheSameBytes)
{
    JobSystem::WorkStealingThreadPool& pool = EngineCore::GetInstance().GetJobSystem();
    // Each helper band takes and gives back one texture slot of the gate before the finish returns.
    std::atomic<uint32> helperBands{0};
    auto gate =
        std::make_shared<AssetDecodeGate>(pool.GetWorkerCount(), 0, [&helperBands] { helperBands.fetch_add(1); });
    TextureCookWorkers workers(pool, gate);

    const GUID material = RegisterCardMaterial(1.0f);
    FarBakeRequest request = MakeRequest(material, s_Workspace / "wide-one-thread.gefar");
    request.Layout.FrameCount = 16;
    request.Layout.FrameSize = 32;
    request.Layout.MipCount = FarFormMipCount(request.Layout.FrameSize);
    request.Key.Config = ComputeFarConfigHash(request.Layout, 0u, 0u, kFarMatchLadder, FarLevelReference{});
    {
        FarRepresentationBaker baker(*m_Services, nullptr);
        baker.Request(request);
        RunFrames(baker, material);
        ASSERT_EQ(baker.GetState(m_Model, request.Combination), FarBakeState::Baked)
            << baker.GetFailure(m_Model, request.Combination);
    }

    FarBakeRequest spread = request;
    spread.Output = s_Workspace / "wide-spread.gefar";
    {
        FarRepresentationBaker baker(*m_Services, &workers);
        baker.Request(spread);
        RunFrames(baker, material);
        ASSERT_EQ(baker.GetState(m_Model, spread.Combination), FarBakeState::Baked)
            << baker.GetFailure(m_Model, spread.Combination);
    }
    EXPECT_GT(helperBands.load(), 0u) << "no band of the finish's encode left the finish's thread";
    const std::vector<char> oneThreadBytes = FileBytes(request.Output);
    ASSERT_FALSE(oneThreadBytes.empty());
    EXPECT_EQ(FileBytes(spread.Output), oneThreadBytes);
}

// A bake queued behind another counts the wait: from its acceptance, before the first bake's turn, to its own
// turn, after the frame that recorded the first.
TEST_F(FarRepresentationGpu, AQueuedBakeCountsItsWaitForTheBakeBeforeIt)
{
    const GUID first = RegisterCardMaterial(1.0f);
    const GUID second = RegisterCardMaterial(1.0f);
    FarRepresentationBaker baker(*m_Services, nullptr);
    baker.Request(MakeRequest(first, s_Workspace / "queued-first.gefar"));
    baker.Request(MakeRequest(second, s_Workspace / "queued-second.gefar"));
    RunFrames(baker, second);
    ASSERT_EQ(baker.GetState(m_Model, FarCombination{{first}}), FarBakeState::Baked);
    ASSERT_EQ(baker.GetState(m_Model, FarCombination{{second}}), FarBakeState::Baked);

    const FarBakeTimings before = baker.GetTimings(m_Model, FarCombination{{first}});
    const FarBakeTimings queued = baker.GetTimings(m_Model, FarCombination{{second}});
    EXPECT_GT(queued.QueueMs, 0.0);
    EXPECT_GE(queued.QueueMs,
              before.GateMs + before.StripsMs + before.FinishMs + before.CheckMs + before.WriteMs + before.HandOffMs);
    EXPECT_GE(queued.TotalMs, queued.QueueMs);
}

TEST_F(FarRepresentationGpu, AModelThatDrawsNothingIsRefusedAndWritesNoFile)
{
    const GUID material = RegisterCardMaterial(0.0f);
    FarRepresentationBaker baker(*m_Services, nullptr);
    const fs::path output = s_Workspace / "empty.gefar";
    const FarBakeRequest request = MakeRequest(material, output);
    baker.Request(request);
    RunFrames(baker, material);
    EXPECT_EQ(baker.GetState(m_Model, request.Combination), FarBakeState::Failed);
    EXPECT_NE(baker.GetFailure(m_Model, request.Combination).find("drew nothing"), std::string::npos)
        << baker.GetFailure(m_Model, request.Combination);
    EXPECT_FALSE(fs::exists(output));
}

TEST_F(FarRepresentationGpu, AMirroredNodeShowsTheSameSideOfAOneSidedCard)
{
    // A one-sided card shows one side only. A node that mirrors flips the winding, as the world pass flips
    // a mirrored instance, so the mirrored card shows the same side from the same frames as the plain one.
    const GUID material = RegisterCardMaterial(1.0f, false);
    const Mathematics::Matrix4x4 mirrored = Mathematics::MakeScale(Mathematics::Vector3(-1.0f, 1.0f, 1.0f));
    std::vector<std::pair<uint8, uint8>> sides;
    for (const bool mirror : {false, true})
    {
        SCOPED_TRACE(mirror ? "mirrored node" : "plain node");
        FarRepresentationBaker baker(*m_Services, nullptr);
        const fs::path output = s_Workspace / (mirror ? "mirrored.gefar" : "plain.gefar");
        const FarBakeRequest request =
            MakeRequest(material, output, mirror ? mirrored : Mathematics::Matrix4x4::Identity());
        baker.Request(request);
        RunFrames(baker, material);
        ASSERT_EQ(baker.GetState(m_Model, request.Combination), FarBakeState::Baked)
            << baker.GetFailure(m_Model, request.Combination);
        FarFormFile file;
        ASSERT_EQ(ReadFarFormFile(output, m_Model, request.Combination, &request.Key, file), FarFormStatus::Hit);
        // Frame (0, 0) looks at the card from near -Z, the frame at the grid's center from near +Z.
        const uint32 middle = file.Layout.FrameCount / 2u;
        sides.emplace_back(CoverageAtFrameCenter(file, 0u, 0u), CoverageAtFrameCenter(file, middle, middle));
        EXPECT_NE(sides.back().first >= 128u, sides.back().second >= 128u)
            << "a one-sided card showed both or neither side";
    }
    ASSERT_EQ(sides.size(), 2u);
    EXPECT_EQ(sides[0].first >= 128u, sides[1].first >= 128u) << "the mirrored node shows the other side";
}

TEST_F(FarRepresentationGpu, ASlotThatNamesNoTextureIsFound)
{
    MaterialDocument document = CardDocument(1.0f);
    EXPECT_EQ(m_Services->Textures().FindMissingTextureSlot(document), "");
    document.textures["albedoMap"] = RegisterTexture().ToString();
    EXPECT_EQ(m_Services->Textures().FindMissingTextureSlot(document), "") << "a registered texture is not missing";
    document.textures["albedoMap"] = GUID::Generate().ToString();
    EXPECT_EQ(m_Services->Textures().FindMissingTextureSlot(document), "albedoMap");
    document.textures["albedoMap"] = "Textures/lost.png";
    EXPECT_EQ(m_Services->Textures().FindMissingTextureSlot(document), "albedoMap") << "a path that found no texture";
}

TEST_F(FarRepresentationGpu, ATextureStillBindingHoldsTheBakeUntilItIsBound)
{
    // A texture of the material is still binding (a load in flight): the bake waits on it alone, and keeps
    // waiting, then bakes once it binds.
    const GUID material = RegisterCardMaterial(1.0f);
    const GUID texture = RegisterTexture();
    FarRepresentationTestAccess::HoldBinding(m_Services->Textures(), material, texture);
    ASSERT_FALSE(m_Services->Textures().IsMaterialTextureBindingComplete(material));
    FarRepresentationBaker baker(*m_Services, nullptr);
    const fs::path output = s_Workspace / "textured.gefar";
    const FarBakeRequest request = MakeRequest(material, output);
    baker.Request(request);

    constexpr std::chrono::milliseconds kRun{500};
    FarBakeState held = FarBakeState::Queued;
    for (int run = 0; run < kBakeBudget / kRun && held != FarBakeState::WaitingForTextures; ++run)
    {
        const std::vector<FarBakeState> states = RunFrames(baker, material, kRun, false);
        ASSERT_FALSE(states.empty());
        ASSERT_FALSE(IsSettled(states.back())) << "the bake ended while its texture was still binding";
        held = states.back();
    }
    ASSERT_EQ(held, FarBakeState::WaitingForTextures);
    const std::vector<FarBakeState> still = RunFrames(baker, material, kRun, false);
    ASSERT_FALSE(still.empty());
    EXPECT_EQ(still.back(), FarBakeState::WaitingForTextures);
    EXPECT_FALSE(fs::exists(output));

    FarRepresentationTestAccess::ReleaseBinding(m_Services->Textures(), material);
    RunFrames(baker, material, kBakeBudget, false);
    EXPECT_EQ(baker.GetState(m_Model, request.Combination), FarBakeState::Baked)
        << baker.GetFailure(m_Model, request.Combination);
    EXPECT_TRUE(fs::exists(output));
}

TEST_F(FarRepresentationGpu, ARequestWhileTheFarFormFinishesIsBakedAfterIt)
{
    const GUID material = RegisterCardMaterial(1.0f);
    FarRepresentationBaker baker(*m_Services, nullptr);
    baker.Request(MakeRequest(material, s_Workspace / "finishing-first.gefar"));
    const std::vector<FarBakeState> states = RunFramesUntil(
        baker, material, [](FarBakeState state) { return state == FarBakeState::Finishing || IsSettled(state); });
    ASSERT_FALSE(states.empty());
    ASSERT_EQ(states.back(), FarBakeState::Finishing);

    FarBakeRequest second = MakeRequest(material, s_Workspace / "finishing-second.gefar");
    second.Layout.FrameSize = 16;
    second.Layout.MipCount = FarFormMipCount(second.Layout.FrameSize);
    second.Key.Config = ComputeFarConfigHash(second.Layout, 0u, 0u, kFarMatchLadder, FarLevelReference{});
    baker.Request(second);
    RunFrames(baker, material);
    ASSERT_EQ(baker.GetState(m_Model, second.Combination), FarBakeState::Baked)
        << "the request that came while the far form finished was lost";
    FarFormFile file;
    EXPECT_EQ(ReadFarFormFile(second.Output, m_Model, second.Combination, &second.Key, file), FarFormStatus::Hit);
    EXPECT_EQ(file.Layout.FrameSize, 16u);
}

TEST_F(FarRepresentationGpu, TheShadersOctahedralMapIsTheCpuOne)
{
    // The shipped GE_OctEncode and GE_OctDecode against the CPU twin the finish and the frame grid use:
    // the six axes, the fold line z = 0, both hemispheres, and a grid of coordinates with its edges.
    std::vector<Mathematics::Vector4> directions;
    for (int axis = 0; axis < 3; ++axis)
        for (const float sign : {1.0f, -1.0f})
        {
            Mathematics::Vector4 direction(0.0f, 0.0f, 0.0f, 0.0f);
            (axis == 0 ? direction.x : axis == 1 ? direction.y : direction.z) = sign;
            directions.push_back(direction);
        }
    constexpr int kSteps = 16;
    const float pi = std::numbers::pi_v<float>;
    for (int latitude = 0; latitude <= kSteps; ++latitude)
        for (int longitude = 0; longitude < 2 * kSteps; ++longitude)
        {
            const float polar = pi * static_cast<float>(latitude) / kSteps; // kSteps / 2 is the fold z = 0
            const float azimuth = pi * static_cast<float>(longitude) / kSteps;
            directions.emplace_back(std::sin(polar) * std::cos(azimuth), std::sin(polar) * std::sin(azimuth),
                                    std::cos(polar), 0.0f);
        }
    std::vector<Mathematics::Vector4> coordinates;
    for (int v = 0; v <= kSteps; ++v)
        for (int u = 0; u <= kSteps; ++u)
            coordinates.emplace_back(static_cast<float>(u) / kSteps, static_cast<float>(v) / kSteps, 0.0f, 0.0f);

    std::string failure;
    const std::vector<Mathematics::Vector4> results = RunOctahedralProbe(directions, coordinates, failure);
    ASSERT_EQ(results.size(), directions.size() + coordinates.size()) << failure;
    constexpr float kTolerance = 1.0e-5f;
    for (std::size_t index = 0; index < directions.size(); ++index)
    {
        const Mathematics::Vector4& d = directions[index];
        const Mathematics::Vector2 cpu = Mathematics::OctahedralEncode(Mathematics::Vector3(d.x, d.y, d.z));
        EXPECT_NEAR(results[index].x, cpu.x, kTolerance) << "encode of direction " << index;
        EXPECT_NEAR(results[index].y, cpu.y, kTolerance) << "encode of direction " << index;
    }
    for (std::size_t index = 0; index < coordinates.size(); ++index)
    {
        const Mathematics::Vector3 cpu =
            Mathematics::OctahedralDecode(Mathematics::Vector2(coordinates[index].x, coordinates[index].y));
        const Mathematics::Vector4& gpu = results[directions.size() + index];
        EXPECT_NEAR(gpu.x, cpu.x, kTolerance) << "decode of coordinate " << index;
        EXPECT_NEAR(gpu.y, cpu.y, kTolerance) << "decode of coordinate " << index;
        EXPECT_NEAR(gpu.z, cpu.z, kTolerance) << "decode of coordinate " << index;
    }
}

namespace
{

// The shapes of the check's tests: a sphere of radius 0.5 m with enough triangles that its whole ladder is above the
// floor, and its coarsest level.
constexpr float kShapeRadius = 0.5f;
constexpr uint32 kShapeSegments = 16u;
constexpr uint32 kShapeRings = 8u;

// A sphere whose last level is `coarsest`, an authored chain with its own vertices.
Mesh SphereWithLastLevel(const Mesh& coarsest)
{
    Mesh mesh = PrimitiveGenerator::GenerateSphere(kShapeRadius, kShapeSegments, kShapeRings);
    mesh.ExtraLODVertices = {coarsest.Vertices};
    mesh.ExtraLODs = {coarsest.Indices};
    mesh.AuthoredLODs = true;
    return mesh;
}

// Dust inside a sphere of radius kShapeRadius: kDustSpecks cubes of kDustHalfExtent, placed by a fixed sequence.
constexpr uint32 kDustSpecks = 400u;
constexpr float kDustHalfExtent = 0.002f;

Mesh DustMesh()
{
    const Mesh speck = PrimitiveGenerator::GenerateCube(kDustHalfExtent);
    Mesh dust{};
    dust.Name = "Dust";
    uint32 state = 1u;
    Mathematics::AABB box = Mathematics::AABB::Empty();
    for (uint32 index = 0; index < kDustSpecks; ++index)
    {
        const float spread = 0.8f * kShapeRadius;
        const float x = (NextDustUnit(state) - 0.5f) * spread;
        const float y = (NextDustUnit(state) - 0.5f) * spread;
        const float z = (NextDustUnit(state) - 0.5f) * spread;
        const uint32 base = static_cast<uint32>(dust.Vertices.size());
        for (Vertex vertex : speck.Vertices)
        {
            vertex.Position[0] += x;
            vertex.Position[1] += y;
            vertex.Position[2] += z;
            box.Expand(Mathematics::Vector3(vertex.Position[0], vertex.Position[1], vertex.Position[2]));
            dust.Vertices.push_back(vertex);
        }
        for (const uint32 corner : speck.Indices)
            dust.Indices.push_back(base + corner);
    }
    dust.MinBounds[0] = box.min.x;
    dust.MinBounds[1] = box.min.y;
    dust.MinBounds[2] = box.min.z;
    dust.MaxBounds[0] = box.max.x;
    dust.MaxBounds[1] = box.max.y;
    dust.MaxBounds[2] = box.max.z;
    return dust;
}

MaterialDocument OpaqueShapeDocument()
{
    MaterialDocument doc{};
    doc.materialName = "FarCheckShape";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    doc.alphaMode = MaterialAlphaMode::Opaque;
    doc.properties["baseColor"] = std::vector<float>{0.6f, 0.4f, 0.2f, 1.0f};
    return doc;
}

} // namespace

// A model of `mesh` as submesh 0 with an opaque material, and the request of its far form as the editor makes it:
// the switch size and the frame size of MeasureFarFormSwitch, the full grid, the sphere of its LOD0.
FarBakeRequest FarRepresentationGpu::RequestForShape(const Mesh& mesh, const fs::path& output)
{
    return RequestForModel(mesh, RegisterMaterial(OpaqueShapeDocument()), kShapeRadius, output);
}

// A model of `mesh` as submesh 0 drawn with `material`, and the request of its far form as the editor makes it, with
// a far sphere of `sphereRadius` about the model's origin.
FarBakeRequest FarRepresentationGpu::RequestForModel(const Mesh& mesh, const GUID& material, float sphereRadius,
                                                     const fs::path& output)
{
    const GUID model = GUID::Generate();
    EXPECT_TRUE(m_Services->GetMeshGPURegistry().RegisterSubmesh({model, 0u}, mesh).IsValid());
    ModelAsset asset(model, "shape.glb");
    asset.SetMeshesForTest({mesh});
    FarBakeRequest request;
    request.Model = model;
    request.Combination.Materials = {material};
    request.Parts = {FarBakePart{0u, material}};
    const FarFormSwitch farSwitch = MeasureFarFormSwitch(asset, request.Combination);
    request.SwitchSizePx = farSwitch.SizePx;
    request.Layout.FrameCount = kFarFormFrameCount;
    request.Layout.FrameSize = farSwitch.FrameSize;
    request.Layout.MipCount = FarFormMipCount(request.Layout.FrameSize);
    request.Layout.SphereRadius = sphereRadius;
    request.Key = {ComputeFarIdentityHash(model, request.Combination), 1u, 2u,
                   ComputeFarConfigHash(request.Layout, 0u, 0u, kFarMatchLadder, FarLevelReference{})};
    request.Output = output;
    return request;
}

// Bakes `request` with `baker` until it is baked or failed, or the budget ends.
void FarRepresentationGpu::BakeToTheEnd(FarRepresentationBaker& baker, const FarBakeRequest& request)
{
    baker.Request(request);
    RunFramesWhile([&baker, &request] { return !IsSettled(baker.GetState(request.Model, request.Combination)); },
                   [&baker](RenderGraph::RGFrame& frame) { baker.DeclareFrame(frame); }, kFullBakeBudget);
}

// A sphere's far form is the sphere from every direction: every size of its ladder passes, so it matches at its
// switch size at the Default and the Loose preset, and the record holds each size and M4 at the anchor.
TEST_F(FarRepresentationGpu, AFarFormOfASphereMatchesAtTheTopOfItsLadder)
{
    const Mesh sphere = PrimitiveGenerator::GenerateSphere(kShapeRadius, kShapeSegments, kShapeRings);
    const FarBakeRequest request = RequestForShape(sphere, s_Workspace / "sphere.gefar");
    const Vector<float> ladder = FarMatchLadder(request.SwitchSizePx, kFarMatchLadder);
    ASSERT_GE(ladder.size(), 3u) << "the sphere's ladder is under the floor; give it more triangles";
    FarRepresentationBaker baker(*m_Services, nullptr);
    BakeToTheEnd(baker, request);
    ASSERT_EQ(baker.GetState(request.Model, request.Combination), FarBakeState::Baked)
        << baker.GetFailure(request.Model, request.Combination);

    const FarMatchRecord record = baker.GetMatch(request.Model, request.Combination);
    ASSERT_EQ(record.Sizes.size(), ladder.size());
    for (const FarMatchSizeRecord& size : record.Sizes)
    {
        RecordProperty(std::format("Size{:.0f}", size.SizePx),
                       std::format("M1 {:.4f} (direction {}), M2 {:.4f}, M3 {:+.4f} (direction {}), unscored {}",
                                   size.TolerantOverlap, size.TolerantOverlapDirection, size.Overlap, size.Luminance,
                                   size.LuminanceDirection, size.Unscored));
        const FarMatchThresholds thresholds = FarMatchThresholdsOf(FarMatchPreset::Default);
        EXPECT_GE(size.TolerantOverlap, thresholds.TolerantOverlap) << "size " << size.SizePx;
        EXPECT_LE(std::fabs(size.Luminance), thresholds.Luminance) << "size " << size.SizePx;
    }
    for (const FarMatchPreset preset : {FarMatchPreset::Default, FarMatchPreset::Loose})
        EXPECT_EQ(EvaluateFarMatch(record, FarMatchThresholdsOf(preset)).Result, FarMatch::Kind::Matched);
    // M4 at the anchor reads the normals of both images; with no normals both read the same fallback, and M4 is 0.
    RecordProperty("M4", std::format("{:+.4f} (direction {})", record.NormalResponse, record.NormalResponseDirection));
    EXPECT_GT(std::fabs(record.NormalResponse), 1.0e-3f) << "M4 at the anchor read no normals";
    EXPECT_LT(record.NormalResponseDirection, kFarMatchDirectionCount);
    FarFormFile file;
    ASSERT_EQ(ReadFarFormFile(request.Output, request.Model, request.Combination, &request.Key, file),
              FarFormStatus::Hit);
    EXPECT_EQ(file.Match, record) << "the file holds the record the baker reports";
}

// A sphere at LOD0 whose last level is a sphere of half its radius, with the same triangles. At the switch the mesh
// draws the half sphere, and the bake and the check draw that level too, so the far form matches its mesh at its
// switch size. A bake of LOD0 against a check of the last level misses the outline at every size.
TEST_F(FarRepresentationGpu, TheBakeAndTheCheckDrawTheLevelOfTheSwitch)
{
    const Mesh coarsest = PrimitiveGenerator::GenerateSphere(0.5f * kShapeRadius, kShapeSegments, kShapeRings);
    const FarBakeRequest request = RequestForShape(SphereWithLastLevel(coarsest), s_Workspace / "smaller-last.gefar");
    ASSERT_GE(FarMatchLadder(request.SwitchSizePx, kFarMatchLadder).size(), 3u);
    FarRepresentationBaker baker(*m_Services, nullptr);
    BakeToTheEnd(baker, request);
    ASSERT_EQ(baker.GetState(request.Model, request.Combination), FarBakeState::Baked)
        << baker.GetFailure(request.Model, request.Combination);

    const FarMatchRecord record = baker.GetMatch(request.Model, request.Combination);
    ASSERT_FALSE(record.Sizes.empty());
    for (const FarMatchSizeRecord& size : record.Sizes)
        RecordProperty(std::format("Size{:.0f}", size.SizePx),
                       std::format("M1 {:.4f}, M2 {:.4f}, M3 {:+.4f}", size.TolerantOverlap, size.Overlap,
                                   size.Luminance));
    EXPECT_EQ(EvaluateFarMatch(record, FarMatchThresholdsOf(FarMatchPreset::Default)).Result, FarMatch::Kind::Matched)
        << "the bake and the check drew different levels";
}

// Dust: specks about one frame texel wide at depths spread through the sphere. The quad's blend of three frames drops
// them, so the check refuses every size that it scores, and the far form is used only below them. Its file and its
// record stay. Below the scored sizes both images cover too little to score, and such a size passes.
TEST_F(FarRepresentationGpu, AFarFormThatTheCheckRefusesKeepsItsFileAndItsRecord)
{
    const FarBakeRequest request = RequestForShape(DustMesh(), s_Workspace / "dust.gefar");
    ASSERT_GE(FarMatchLadder(request.SwitchSizePx, kFarMatchLadder).size(), 3u);
    FarRepresentationBaker baker(*m_Services, nullptr);
    BakeToTheEnd(baker, request);
    ASSERT_EQ(baker.GetState(request.Model, request.Combination), FarBakeState::Baked)
        << baker.GetFailure(request.Model, request.Combination);

    const FarMatchRecord record = baker.GetMatch(request.Model, request.Combination);
    ASSERT_FALSE(record.Sizes.empty());
    for (const FarMatchSizeRecord& size : record.Sizes)
        RecordProperty(std::format("Size{:.0f}", size.SizePx),
                       std::format("M1 {:.4f}, M2 {:.4f}, unscored {}", size.TolerantOverlap, size.Overlap,
                                   size.Unscored));
    const FarMatch match = EvaluateFarMatch(record, FarMatchThresholdsOf(FarMatchPreset::Default));
    EXPECT_EQ(match.Result, FarMatch::Kind::Limited);
    EXPECT_LT(match.SizePx, 0.5f * request.SwitchSizePx) << "the check let the dust's quad draw near its switch size";
    FarFormFile file;
    ASSERT_EQ(ReadFarFormFile(request.Output, request.Model, request.Combination, &request.Key, file),
              FarFormStatus::Hit)
        << "a refused far form keeps its file";
    EXPECT_EQ(file.Match, record) << "a refused far form keeps its record";
}

// The check runs between the finish and the write: no file exists before the far form is checked, nor on the frame
// that starts the check, when the far material's capture variant is still cold; the file that the bake writes holds
// the check's record.
TEST_F(FarRepresentationGpu, NoFileIsWrittenUntilTheCheckRuns)
{
    const Mesh sphere = PrimitiveGenerator::GenerateSphere(kShapeRadius, kShapeSegments, kShapeRings);
    const FarBakeRequest request = RequestForShape(sphere, s_Workspace / "written-after-check.gefar");
    FarRepresentationBaker baker(*m_Services, nullptr);
    bool writtenEarly = false;
    std::vector<FarBakeState> seen;
    baker.Request(request);
    RunFramesWhile(
        [&baker, &request]
        {
            const FarBakeState state = baker.GetState(request.Model, request.Combination);
            return state != FarBakeState::Baked && state != FarBakeState::Failed;
        },
        [&baker, &request, &writtenEarly, &seen](RenderGraph::RGFrame& frame)
        {
            baker.DeclareFrame(frame);
            const FarBakeState state = baker.GetState(request.Model, request.Combination);
            const bool firstChecking = state == FarBakeState::Checking &&
                                       std::find(seen.begin(), seen.end(), FarBakeState::Checking) == seen.end();
            const bool beforeCheck = state != FarBakeState::Checking && state != FarBakeState::Baked;
            if ((beforeCheck || firstChecking) && fs::exists(request.Output))
                writtenEarly = true;
            if (seen.empty() || seen.back() != state)
                seen.push_back(state);
        },
        kFullBakeBudget);
    ASSERT_EQ(baker.GetState(request.Model, request.Combination), FarBakeState::Baked)
        << baker.GetFailure(request.Model, request.Combination);
    EXPECT_FALSE(writtenEarly) << "the file was written before the check ended";
    const auto checking = std::find(seen.begin(), seen.end(), FarBakeState::Checking);
    ASSERT_NE(checking, seen.end()) << "the bake never checked";
    EXPECT_NE(std::find(seen.begin(), checking, FarBakeState::Finishing), checking) << "the check ran before the finish";
    EXPECT_GT(baker.GetTimings(request.Model, request.Combination).CheckPasses, 0u);
    FarFormFile file;
    ASSERT_EQ(ReadFarFormFile(request.Output, request.Model, request.Combination, &request.Key, file),
              FarFormStatus::Hit);
    EXPECT_EQ(file.Match.Sizes.size(), FarMatchLadder(request.SwitchSizePx, kFarMatchLadder).size())
        << "the file was written before the check filled its record";
}

// A newer request of a far form that is checked ends the check: the newer request bakes, and the older one writes no
// file, so no record mixes the older maps with the newer request.
TEST_F(FarRepresentationGpu, ARequestWhileTheFarFormIsCheckedIsBakedInsteadOfIt)
{
    const Mesh sphere = PrimitiveGenerator::GenerateSphere(kShapeRadius, kShapeSegments, kShapeRings);
    const FarBakeRequest first = RequestForShape(sphere, s_Workspace / "checking-first.gefar");
    FarRepresentationBaker baker(*m_Services, nullptr);
    baker.Request(first);
    RunFramesWhile(
        [&baker, &first]
        {
            const FarBakeState state = baker.GetState(first.Model, first.Combination);
            return state != FarBakeState::Checking && !IsSettled(state);
        },
        [&baker](RenderGraph::RGFrame& frame) { baker.DeclareFrame(frame); }, kFullBakeBudget);
    ASSERT_EQ(baker.GetState(first.Model, first.Combination), FarBakeState::Checking)
        << baker.GetFailure(first.Model, first.Combination);

    FarBakeRequest second = first;
    second.Output = s_Workspace / "checking-second.gefar";
    second.Layout.FrameSize = 16;
    second.Layout.MipCount = FarFormMipCount(second.Layout.FrameSize);
    second.Key.Config = ComputeFarConfigHash(second.Layout, 0u, 0u, kFarMatchLadder, FarLevelReference{});
    BakeToTheEnd(baker, second);
    ASSERT_EQ(baker.GetState(second.Model, second.Combination), FarBakeState::Baked)
        << baker.GetFailure(second.Model, second.Combination);
    EXPECT_FALSE(fs::exists(first.Output)) << "the superseded check went on and wrote its file";
    FarFormFile file;
    ASSERT_EQ(ReadFarFormFile(second.Output, second.Model, second.Combination, &second.Key, file), FarFormStatus::Hit);
    EXPECT_EQ(file.Layout.FrameSize, 16u);
}

namespace
{

// The near and far planes of the tile clamp test's camera, in sphere radii from the sphere's center.
constexpr float kCheckDepthMarginRadii = 1.5f;
// The render rule of a far form against the full model, the rule of the design's 2e: at every direction, plain
// coverage overlap (M2) at least 0.90 and covered mean base-color luminance (M3) within 3%.
constexpr float kRenderRuleOverlap = 0.90f;
constexpr float kRenderRuleLuminance = 0.03f;

// The 30 directions of the far representation design (2e), from the model's center toward the eye, by
// azimuth from +Z toward +X and elevation above the horizontal plane: rule R1 (azimuths 15 to 315 in steps
// of 60 at four elevations) and rule R2 (azimuths 45 to 345 at -25 degrees).
Vector<Mathematics::Vector3> RenderTestDirections()
{
    constexpr float kAzimuthStep = 60.0f;
    Vector<std::pair<float, float>> azimuthElevation;
    for (const float elevation : {-10.0f, 15.0f, 45.0f, 80.0f})
        for (float azimuth = 15.0f; azimuth < 360.0f; azimuth += kAzimuthStep)
            azimuthElevation.emplace_back(azimuth, elevation);
    for (float azimuth = 45.0f; azimuth < 360.0f; azimuth += kAzimuthStep)
        azimuthElevation.emplace_back(azimuth, -25.0f);
    Vector<Mathematics::Vector3> directions;
    for (const auto& [azimuth, elevation] : azimuthElevation)
        directions.emplace_back(std::sin(Mathematics::ToRadians(azimuth)) * std::cos(Mathematics::ToRadians(elevation)),
                                std::sin(Mathematics::ToRadians(elevation)),
                                std::cos(Mathematics::ToRadians(azimuth)) * std::cos(Mathematics::ToRadians(elevation)));
    return directions;
}

// A resolved image as RGBA8 for a picture of the record: sRGB color, alpha 255 where the image is covered.
std::vector<uint8> ResolvedImagePixels(const FarResolvedImage& image)
{
    const auto toByte = [](float value) { return static_cast<uint8>(std::lround(Math::Clamp01(value) * 255.0f)); };
    std::vector<uint8> rgba(static_cast<std::size_t>(image.Size) * image.Size * 4u, 0);
    for (std::size_t texel = 0; texel < image.Coverage.size(); ++texel)
    {
        const Mathematics::Vector3& linear = image.LinearColor[texel];
        const ColorSRGB color = ColorLinear(linear.x, linear.y, linear.z).ToSRGB();
        rgba[texel * 4u + 0] = toByte(color.r);
        rgba[texel * 4u + 1] = toByte(color.g);
        rgba[texel * 4u + 2] = toByte(color.b);
        rgba[texel * 4u + 3] = image.Coverage[texel] >= kFarOutlineLevel ? uint8(255) : uint8(0);
    }
    return rgba;
}

// The maps of `layout` as they would be at an atlas of `atlasSide` texels, every BC7 and BC5 block zero, with no map 3.
FarFormMaps ZeroMaps(const FarFormLayout& layout, uint32 atlasSide)
{
    constexpr std::size_t kWideBlockBytes = 16u;
    FarFormMaps maps;
    for (uint32 level = 0; level < layout.MipCount; ++level)
    {
        const uint32 blocksPerSide = ((atlasSide >> level) + 3u) / 4u;
        const std::size_t bytes = static_cast<std::size_t>(blocksPerSide) * blocksPerSide * kWideBlockBytes;
        maps.Map0.emplace_back(bytes, uint8(0));
        maps.Map1.emplace_back(bytes, uint8(0));
        maps.Map2.emplace_back(bytes, uint8(0));
    }
    return maps;
}

// Puts a zero level of twice the side of `map`'s top level above it, as an upload keeps map 0 one level finer.
void AddFinerTopLevel(Vector<Vector<uint8>>& map, uint32 atlasSide)
{
    constexpr std::size_t kWideBlockBytes = 16u;
    const uint32 blocksPerSide = (2u * atlasSide + 3u) / 4u;
    map.insert(map.begin(), Vector<uint8>(static_cast<std::size_t>(blocksPerSide) * blocksPerSide * kWideBlockBytes,
                                          uint8(0)));
}

FarFormLayout SmallLayout()
{
    FarFormLayout layout;
    layout.FrameCount = 4;
    layout.FrameSize = 8;
    layout.MipCount = FarFormMipCount(layout.FrameSize);
    layout.SphereRadius = 0.75f;
    return layout;
}

// One direction's line of the render test's record.
std::string DescribeScore(const Mathematics::Vector3& direction, const FarMatchScore& score)
{
    return std::format("direction ({:.3f}, {:.3f}, {:.3f}): M1 {:.4f}, M2 {:.4f}, M3 {:+.4f} (luminance {:.4f} "
                       "against {:.4f}), M4 above/side/below {:.3f}/{:.3f}/{:.3f} against {:.3f}/{:.3f}/{:.3f}, "
                       "covered {} against {}",
                       direction.x, direction.y, direction.z, score.TolerantOverlap, score.Overlap,
                       score.LuminanceDifference(), score.CandidateLuminance, score.ReferenceLuminance,
                       score.CandidateResponse.Above, score.CandidateResponse.Side, score.CandidateResponse.Below,
                       score.ReferenceResponse.Above, score.ReferenceResponse.Side, score.ReferenceResponse.Below,
                       score.CandidateCovered, score.ReferenceCovered);
}

// The name of a match's kind in a record line.
std::string_view MatchKindName(FarMatch::Kind kind)
{
    switch (kind)
    {
    case FarMatch::Kind::Matched: return "matched";
    case FarMatch::Kind::Limited: return "limited";
    case FarMatch::Kind::AboveLadder: return "above the ladder";
    case FarMatch::Kind::NoSize: return "no size";
    }
    return "matched";
}

// The bench tree's switch under each preset, from the record that its bake wrote: the match and the size that a view
// draws it below at the project's default Triangle Density Limit; the worst M1, M3, density and thin-parts share of
// each size; and M4 at the anchor.
void RecordBenchTreeSwitchSizes(const FarMatchRecord& match)
{
    for (const FarMatchSizeRecord& size : match.Sizes)
        ::testing::Test::RecordProperty(
            std::format("BenchSize{:.1f}", size.SizePx),
            std::format("M1 {:.4f} (direction {}), M3 {:+.4f} (direction {}), density {:+.4f} (direction {}), thin parts "
                        "kept {:.4f} (direction {}), unscored {}",
                        size.TolerantOverlap, size.TolerantOverlapDirection, size.Luminance, size.LuminanceDirection,
                        size.Density, size.DensityDirection, size.ThinPartsKept, size.ThinPartsKeptDirection,
                        size.Unscored));
    for (const FarMatchPreset preset : kFarMatchPresets)
    {
        const FarMatch matched = EvaluateFarMatch(match, FarMatchThresholdsOf(preset));
        ::testing::Test::RecordProperty(
            std::format("Switch{}", DisplayName(preset)),
            std::format("{}, match {:.1f} px, shown {:.1f} px at density limit {:.2f}",
                        MatchKindName(matched.Result), matched.SizePx,
                        FarFormShownSizePx(match, LodProjectSettings::kDefaultLodDensityBudget, preset),
                        LodProjectSettings::kDefaultLodDensityBudget));
    }
    ::testing::Test::RecordProperty("BenchM4", std::format("{:+.4f} (direction {}), anchor {:.1f} px",
                                                           match.NormalResponse, match.NormalResponseDirection,
                                                           match.SwitchSizePx));
}

// The part of `model`'s submesh at `level`, drawn with `material` and `winding`; null fields where one is not
// registered yet.
FarMatchPart FindCapturedPart(RenderServices& services, const GUID& model, uint32 submesh, const GUID& material,
                              uint32 level, FrontFace winding)
{
    MeshGPURegistry& registry = services.GetMeshGPURegistry();
    FarMatchPart part;
    part.DrawMaterial = services.Materials().Registry().Find(material);
    const MeshGPUHandle handle = registry.FindHandle({model, submesh});
    part.Entry = handle.IsValid() ? registry.Find(handle) : nullptr;
    if (part.Entry && !registry.TryGetDrawableBindings(*part.Entry, part.Bindings))
        part.Entry = nullptr;
    if (part.Entry)
        part.Range = FarCaptureLevelRange(*part.Entry, level);
    part.Winding = winding;
    return part;
}

// Whether every part can draw in the capture shape: its material, its entry, its pipeline and its capture
// variant, and the textures of `textured` bound.
bool AreCapturePartsReady(RenderServices& services, const std::vector<FarMatchPart>& parts,
                          std::initializer_list<GUID> textured)
{
    for (const GUID& material : textured)
        if (!services.Textures().IsMaterialTextureBindingComplete(material))
            return false;
    for (const FarMatchPart& part : parts)
        if (!part.DrawMaterial || !part.Entry || !part.DrawMaterial->GetGraphicsPipelineId().IsValid() ||
            !IsFarCaptureVariantReady(services, *part.DrawMaterial, *part.Entry, part.Bindings, part.Winding))
            return false;
    return true;
}

// What the check's capture pass draws, and from where. Parts holds the reference parts, then the candidate.
struct CheckCaptureSetup
{
    ViewId View;
    Rendering::CameraData Camera{};
    float NearPlane = 0.0f;
    float FarPlane = 0.0f;
    uint32 Tile = 0;
    std::vector<FarMatchPart> Parts;
    Vector<Mathematics::Matrix4x4> Models;
    FrontFace Winding{};
};

// Records the capture of `setup` with the check's own tiles (RecordFarMatchTiles).
void RecordCheckCapture(RenderServices& services, RenderGraph::RGContext& ctx, ResolvedPassResources resources,
                        const CheckCaptureSetup& setup, std::atomic<bool>& failed)
{
    const std::span<const FarMatchPart> parts(setup.Parts);
    RecordFarMatchTiles(services, setup.View, ctx, std::move(resources), parts.first(parts.size() - 1u),
                        parts.last(1u), setup.Models, setup.Tile, failed);
}

// A part that the check's capture draws: a registered submesh at a level, with a registered material.
struct CheckPartSource
{
    GUID Model;
    uint32 Submesh = 0;
    GUID Material;
    uint32 Level = 0;
};

// Finds the part of each of `sources` into `setup.Parts`, in order. True when every part can draw in the capture
// shape and the textures of the materials in `textured` are bound.
bool FindCheckCaptureParts(RenderServices& services, const Vector<CheckPartSource>& sources,
                           std::initializer_list<GUID> textured, CheckCaptureSetup& setup)
{
    setup.Parts.clear();
    for (const CheckPartSource& source : sources)
        setup.Parts.push_back(
            FindCapturedPart(services, source.Model, source.Submesh, source.Material, source.Level, setup.Winding));
    return AreCapturePartsReady(services, setup.Parts, textured);
}

// The three readbacks of the check's capture. They ride one submission, so they resolve together while the
// frame that owns them lives.
struct CheckCaptureReadback
{
    bool Declared = false;
    bool ReadBack = false;
    std::shared_ptr<std::atomic<bool>> RecordFailed = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<RGReadbackTicket> ColorTicket, NormalDepthTicket, SurfaceTicket;
    ViewReadbackResult Color, NormalDepth, Surface;

    // Takes the results when they arrive; true while the capture still waits for them.
    bool Pending()
    {
        if (Declared && !ReadBack && ColorTicket && ColorTicket->TryGet(Color))
            ReadBack = NormalDepthTicket->TryGet(NormalDepth) && SurfaceTicket->TryGet(Surface);
        return !ReadBack && !(Declared && ColorTicket && ColorTicket->IsConsumed());
    }
};

// Declares the capture pass of `setup` in `frame`, once, and its three readbacks into `readback`.
void DeclareCheckCapture(RenderGraph::RGFrame& frame, IDevice& device, RenderServices& services,
                         const CheckCaptureSetup& setup, CheckCaptureReadback& readback)
{
    if (readback.Declared)
        return;
    readback.Declared = true;
    const FarCaptureTargets targets = CreateFarCaptureTargets(
        frame, "FarMatchTest:", static_cast<uint32>(setup.Models.size()) * setup.Tile, 2u * setup.Tile);
    ResolvedPassResources resources;
    if (!targets.IsValid() ||
        !BuildFarCaptureResources(frame, services, setup.Camera, setup.NearPlane, setup.FarPlane, setup.Tile, resources))
    {
        readback.RecordFailed->store(true);
        return;
    }
    AddFarCapturePass(frame, "FarMatchTest:Pass", targets,
                      [&services, setup, resources, failed = readback.RecordFailed](RenderGraph::RGContext& ctx) mutable
                      { RecordCheckCapture(services, ctx, std::move(resources), setup, *failed); });
    readback.ColorTicket = RequestTextureReadbackRG(&device, frame, targets.Color, "FarMatchTest:ColorReadback");
    readback.NormalDepthTicket =
        RequestTextureReadbackRG(&device, frame, targets.NormalDepth, "FarMatchTest:NormalDepthReadback");
    readback.SurfaceTicket = RequestTextureReadbackRG(&device, frame, targets.Surface, "FarMatchTest:ExtraReadback");
}

} // namespace

// A map baked at another frame size than the layout names: the far material refuses it at bind time, states the
// cause and the fix, and leaves nothing registered. The caller names the far form, so the error does not.
TEST_F(FarRepresentationGpu, AMapOfAnotherExtentKeepsTheFarMaterialFromRegistering)
{
    const FarFormLayout layout = SmallLayout();
    const FarFormMaps larger = ZeroMaps(layout, 2u * layout.FrameCount * layout.FrameSize);
    std::string error;
    const std::unique_ptr<FarFormMaterial> material =
        FarFormMaterial::Create(*m_Services, m_Model, 1u, FarFormMaterialUse::Check, layout, larger, error);
    EXPECT_EQ(material, nullptr) << "maps of twice the layout's extent registered";
    EXPECT_EQ(error.find(m_Model.ToString()), std::string::npos) << "the cause names the model: " << error;
    EXPECT_EQ(error.find("far form"), std::string::npos) << "the cause names the far form: " << error;
    EXPECT_NE(error.find("in map 0, level 0 holds"), std::string::npos) << error;
    EXPECT_NE(error.find("; bake the impostor again"), std::string::npos) << error;
    EXPECT_EQ(error.find("pass the tightly packed bytes"), std::string::npos) << "a fix a user cannot act on: " << error;
    EXPECT_EQ(m_Services->Materials().Registry().Find(FarFormMaterial::DeriveGuid(m_Model, 1u, FarFormMaterialUse::Check)),
              nullptr);
}

// Only map 0 can hold one level more than the layout, of frames twice as large: such a map 0 registers, and a map 1
// with one level more is refused at bind time with the count of its levels.
TEST_F(FarRepresentationGpu, OnlyMapZeroMayHoldOneLevelMoreThanTheLayout)
{
    const FarFormLayout layout = SmallLayout();
    const uint32 atlasSide = layout.FrameCount * layout.FrameSize;
    std::string error;
    FarFormMaps finerMap0 = ZeroMaps(layout, atlasSide);
    AddFinerTopLevel(finerMap0.Map0, atlasSide);
    const std::unique_ptr<FarFormMaterial> registered =
        FarFormMaterial::Create(*m_Services, m_Model, 7u, FarFormMaterialUse::Check, layout, finerMap0, error);
    EXPECT_NE(registered, nullptr) << "a map 0 one level finer did not register: " << error;

    error.clear();
    FarFormMaps finerMap1 = ZeroMaps(layout, atlasSide);
    AddFinerTopLevel(finerMap1.Map1, atlasSide);
    const std::unique_ptr<FarFormMaterial> refused =
        FarFormMaterial::Create(*m_Services, m_Model, 8u, FarFormMaterialUse::Check, layout, finerMap1, error);
    EXPECT_EQ(refused, nullptr) << "a map 1 one level finer registered";
    EXPECT_NE(error.find("map 1 holds"), std::string::npos) << error;
    EXPECT_EQ(m_Services->Materials().Registry().Find(FarFormMaterial::DeriveGuid(m_Model, 8u, FarFormMaterialUse::Check)),
              nullptr);
}

// Release unregisters the far material, then discards its maps: once the texture service drains, no slot of
// the bindless set holds either map.
TEST_F(FarRepresentationGpu, AReleasedFarMaterialLeavesNoSlotOfItsMaps)
{
    ASSERT_TRUE(m_Services->Textures().IsBindlessEnabled()) << "the test reads the bindless slots of the maps";
    const FarFormLayout layout = SmallLayout();
    std::string error;
    std::unique_ptr<FarFormMaterial> farMaterial =
        FarFormMaterial::Create(*m_Services, m_Model, 2u, FarFormMaterialUse::Draw, layout,
                                ZeroMaps(layout, layout.FrameCount * layout.FrameSize), error);
    ASSERT_NE(farMaterial, nullptr) << error;
    const GUID guid = farMaterial->GetGuid();
    const Material* material = m_Services->Materials().Registry().Find(guid);
    ASSERT_NE(material, nullptr);
    EXPECT_EQ(material->GetSamplerPreset(), SamplerPreset::LinearRepeatIsotropic) << "the maps read with anisotropy";
    const TextureHandle map0 = material->GetTexture(HashStringId(FarFormMaterial::kMap0Slot));
    const TextureHandle map1 = material->GetTexture(HashStringId(FarFormMaterial::kMap1Slot));
    ASSERT_TRUE(map0.IsValid() && map1.IsValid());
    ASSERT_GT(FarRepresentationTestAccess::BindlessSlotsOf(m_Services->Textures(), map0), 0u);
    ASSERT_GT(FarRepresentationTestAccess::BindlessSlotsOf(m_Services->Textures(), map1), 0u);

    farMaterial.reset();
    m_Services->Textures().FlushPendingUploads();
    EXPECT_EQ(m_Services->Materials().Registry().Find(guid), nullptr) << "the far material is still registered";
    EXPECT_EQ(FarRepresentationTestAccess::BindlessSlotsOf(m_Services->Textures(), map0), 0u);
    EXPECT_EQ(FarRepresentationTestAccess::BindlessSlotsOf(m_Services->Textures(), map1), 0u);
}

namespace
{

// The GPU bytes that the memory statistics show for the resident far forms of every far form feature alive.
uint64 ResidentFarFormMapBytes()
{
    uint64 bytes = 0;
    for (const Memory::StatsEntry& entry : Memory::SnapshotStats())
        if (entry.Name == kFarFormMapsStatsName)
            bytes += entry.Bytes;
    return bytes;
}

// A NamedFarForm's file: 2 x 2 frames of 128 texels.
constexpr uint32 kNamedFarFormFrameCount = 2u;
constexpr uint32 kNamedFarFormFrameSize = 128u;

// The bytes of a 16-byte-per-block chain (BC7 or BC5) of NamedFarForm frames of `frameSize` texels, every level.
uint64 NamedFarFormChainBytes(uint32 frameSize)
{
    FarFormLayout layout;
    layout.FrameCount = kNamedFarFormFrameCount;
    layout.FrameSize = frameSize;
    layout.MipCount = FarFormMipCount(frameSize);
    uint64 bytes = 0;
    for (uint32 level = 0; level < layout.MipCount; ++level)
        bytes += FarFormAtlasLevelBytes(layout, level);
    return bytes;
}

// The GPU bytes of the maps of a NamedFarForm, which has no map 3, uploaded with frames of `frameSize` texels: maps 1
// and 2 at that size, map 0 one level finer up to the baked size (FarFormMap0FrameSize).
uint64 NamedFarFormMapBytes(uint32 frameSize)
{
    return NamedFarFormChainBytes(FarFormMap0FrameSize(kNamedFarFormFrameSize, frameSize)) +
           2u * NamedFarFormChainBytes(frameSize);
}

// A far form that an admitted placement of world 1 names, with its file located, and the far form feature that
// FarPlacementSystem updates in a host. The file has 2 x 2 frames of 128 texels and records a switch size of 91 px,
// so at a density budget above 0 the feature uploads some of its levels. `editFile` changes the file before it is
// written.
struct NamedFarForm
{
    static constexpr uint64 kWorld = 1u;

    NamedFarForm(const GUID& model, const fs::path& file, FarMatchRecord match = {},
                 const Mathematics::Vector3& sphereCenter = {}, float sphereRadius = 2.0f,
                 Vector<FarFormPartReach> parts = {}, const std::function<void(FarFormFile&)>& editFile = {})
        : Combination(NamedCombination(model, parts)),
          Identity(ComputeFarIdentityHash(model, Combination)), Jobs(2),
          Feature(EngineCore::GetInstance().GetAssetManager().GetRegistry(), Jobs)
    {
        FarFormFile far;
        far.Model = model;
        far.Combination = Combination;
        far.Layout.FrameCount = kNamedFarFormFrameCount;
        far.Layout.FrameSize = kNamedFarFormFrameSize;
        far.Layout.MipCount = FarFormMipCount(far.Layout.FrameSize);
        far.Layout.SphereCenter = sphereCenter;
        far.Layout.SphereRadius = sphereRadius;
        far.Layout.Parts = parts.empty() ? CardReach(model, Combination) : std::move(parts);
        far.Key = {Identity, 1u, 2u, 3u};
        far.Match = std::move(match);
        far.Match.SwitchSizePx = 91.0f;
        far.Maps = ZeroMaps(far.Layout, far.Layout.FrameCount * far.Layout.FrameSize);
        if (editFile)
            editFile(far);
        EXPECT_TRUE(WriteFarFormFile(file, far));
        Feature.SetFileLocator([file](const GUID&, const FarCombination&) { return std::optional<fs::path>(file); });

        FarPlacementResult result;
        result.Model = model;
        result.Placement.State = FarPlacementState::Formed;
        result.Placement.Combination = Combination;
        result.Identity = Identity;
        result.Admitted = true;
        const std::vector<std::pair<ECS::EntityHandle, FarPlacementResult>> placements = {{ECS::EntityHandle{}, result}};
        Feature.SetNamedFarForms(kWorld, placements);
    }

    // The combination of a far form whose parts are `parts`: one material per submesh up to the last part's; the card's
    // one submesh when `parts` is empty.
    static FarCombination NamedCombination(const GUID& model, const Vector<FarFormPartReach>& parts)
    {
        const uint32 submeshes = parts.empty() ? 1u : parts.back().Submesh + 1u;
        FarCombination combination;
        for (uint32 submesh = 0; submesh < submeshes; ++submesh)
            combination.Materials.push_back(GUID::Derive(
                model, submesh == 0u ? std::string("far-form-feature-test/leaves")
                                     : std::format("far-form-feature-test/part-{}", submesh)));
        return combination;
    }

    // The stored points of the fixture's card mesh, the one submesh of `model`.
    static Vector<FarFormPartReach> CardReach(const GUID& model, const FarCombination& combination)
    {
        ModelAsset card(model, "card.glb");
        card.SetMeshesForTest({MakeCardMesh()});
        return MeasureFarFormPartReach(card, combination);
    }

    // The memory statistics count the maps of a far form from the frame that marks it resident; it is the only one.
    bool IsResident() const { return ResidentFarFormMapBytes() > 0u; }
    const FarFormMaterial* FarMaterial() const { return FarRepresentationTestAccess::MaterialOf(Feature, Identity); }

    FarCombination Combination;
    uint64 Identity = 0;
    JobSystem::WorkStealingThreadPool Jobs;
    FarFormRenderFeature Feature;
};

// The texture that the registered far material of `farForm` holds in `slot`; none when no far material is registered.
TextureHandle FarFormMap(RenderServices& services, const NamedFarForm& farForm, const char* slot)
{
    const FarFormMaterial* farMaterial = farForm.FarMaterial();
    const Material* material = farMaterial ? services.Materials().Registry().Find(farMaterial->GetGuid()) : nullptr;
    return material ? material->GetTexture(HashStringId(slot)) : TextureHandle{};
}

// What a frame showed of the far form's residency against the pipelines of its draw far material.
struct ResidencyRecord
{
    bool HeldWithItsMaterial = false;
    bool PublishedWhenResident = false;
    bool BuildingWhenResident = true;
};

void RecordResidency(RenderServices& services, const NamedFarForm& farForm, ResidencyRecord& record)
{
    const FarFormMaterial* farMaterial = farForm.FarMaterial();
    if (farMaterial == nullptr)
        return;
    if (!farForm.IsResident())
    {
        record.HeldWithItsMaterial = true;
        return;
    }
    const Material* material = services.Materials().Registry().Find(farMaterial->GetGuid());
    record.PublishedWhenResident = material && material->GetGraphicsPipelineId().IsValid();
    record.BuildingWhenResident = !material || services.Materials().Variants().HasPipelineBuildsInFlight(*material);
}

} // namespace

// The part of admission that step 2 has (design 4f item 2): the feature marks a far form resident only once the base
// pipeline of its draw far material is published and no pipeline of it builds. The pipelines of each drawing view's
// pass formats are extraction's admission.
TEST_F(FarRepresentationGpu, AFarFormIsResidentOnlyOnceItsBasePipelineIsPublishedAndNoPipelineBuilds)
{
    NamedFarForm farForm(m_Model, s_Workspace / (GUID::Generate().ToString() + ".gefar"));
    ResidencyRecord record;
    RunFramesWhile([&] { return !farForm.IsResident(); },
                   [&](RenderGraph::RGFrame&)
                   {
                       farForm.Feature.Update(*m_Services);
                       RecordResidency(*m_Services, farForm, record);
                   },
                   kBakeBudget, false);

    ASSERT_TRUE(farForm.IsResident()) << "the far form did not become resident";
    EXPECT_TRUE(record.HeldWithItsMaterial) << "resident in the frame that registered its far material";
    EXPECT_TRUE(record.PublishedWhenResident) << "resident before its base pipeline was published";
    EXPECT_FALSE(record.BuildingWhenResident) << "resident while a pipeline of its far material builds";
}

// The plan's AReleasedDrawMaterialLeavesNoSlotOfItsMaps, through the feature: a far form that no world names leaves
// in the next Update, its draw far material is unregistered, and once the texture service drains no bindless slot
// holds either map.
TEST_F(FarRepresentationGpu, AFarFormThatNoWorldNamesLeavesNoSlotOfItsMaps)
{
    ASSERT_TRUE(m_Services->Textures().IsBindlessEnabled()) << "the test reads the bindless slots of the maps";
    NamedFarForm farForm(m_Model, s_Workspace / (GUID::Generate().ToString() + ".gefar"));
    RunFramesWhile([&] { return !farForm.IsResident(); },
                   [&](RenderGraph::RGFrame&) { farForm.Feature.Update(*m_Services); }, kBakeBudget, false);
    ASSERT_TRUE(farForm.IsResident()) << "the far form did not become resident";
    const GUID guid = farForm.FarMaterial()->GetGuid();
    const TextureHandle map0 = FarFormMap(*m_Services, farForm, FarFormMaterial::kMap0Slot);
    const TextureHandle map1 = FarFormMap(*m_Services, farForm, FarFormMaterial::kMap1Slot);
    ASSERT_GT(FarRepresentationTestAccess::BindlessSlotsOf(m_Services->Textures(), map0), 0u);
    ASSERT_GT(FarRepresentationTestAccess::BindlessSlotsOf(m_Services->Textures(), map1), 0u);

    farForm.Feature.SetNamedFarForms(NamedFarForm::kWorld, {});
    farForm.Feature.Update(*m_Services);
    m_Services->Textures().FlushPendingUploads();

    EXPECT_EQ(ResidentFarFormMapBytes(), 0u) << "the memory statistics still count the maps of the far form";
    EXPECT_EQ(farForm.FarMaterial(), nullptr) << "the feature still holds the far material";
    EXPECT_EQ(m_Services->Materials().Registry().Find(guid), nullptr) << "the draw far material is still registered";
    EXPECT_EQ(FarRepresentationTestAccess::BindlessSlotsOf(m_Services->Textures(), map0), 0u);
    EXPECT_EQ(FarRepresentationTestAccess::BindlessSlotsOf(m_Services->Textures(), map1), 0u);
}

// The device rebuild seam as the neighbors' tests call it, on a device that is not lost: the feature forgets the maps
// that a rebuild frees, with no discard that could free a texture of the new device, and makes the far form resident
// again with new maps from its file.
TEST_F(FarRepresentationGpu, AFarFormIsResidentAgainWithNewMapsAfterADeviceRebuild)
{
    ASSERT_TRUE(m_Services->Textures().IsBindlessEnabled()) << "the test reads the bindless slots of the maps";
    NamedFarForm farForm(m_Model, s_Workspace / (GUID::Generate().ToString() + ".gefar"));
    RunFramesWhile([&] { return !farForm.IsResident(); },
                   [&](RenderGraph::RGFrame&) { farForm.Feature.Update(*m_Services); }, kBakeBudget, false);
    ASSERT_TRUE(farForm.IsResident()) << "the far form did not become resident";
    const TextureHandle oldMap0 = FarFormMap(*m_Services, farForm, FarFormMaterial::kMap0Slot);
    ASSERT_TRUE(oldMap0.IsValid());

    farForm.Feature.OnDeviceRebuilt(m_Device.get());
    const auto holdsTheOldMap = [&] { return FarFormMap(*m_Services, farForm, FarFormMaterial::kMap0Slot) == oldMap0; };
    RunFramesWhile([&] { return !farForm.IsResident() || holdsTheOldMap(); },
                   [&](RenderGraph::RGFrame&) { farForm.Feature.Update(*m_Services); }, kBakeBudget, false);
    m_Services->Textures().FlushPendingUploads();

    const TextureHandle newMap0 = FarFormMap(*m_Services, farForm, FarFormMaterial::kMap0Slot);
    EXPECT_TRUE(farForm.IsResident()) << "the far form is not resident after the rebuild";
    EXPECT_TRUE(newMap0.IsValid() && newMap0 != oldMap0) << "the far material still holds the map of the old device";
    EXPECT_GT(FarRepresentationTestAccess::BindlessSlotsOf(m_Services->Textures(), newMap0), 0u);
    EXPECT_GT(FarRepresentationTestAccess::BindlessSlotsOf(m_Services->Textures(), oldMap0), 0u)
        << "the release after the rebuild discarded a map that the rebuild had freed";
}

// A budget that shows larger sizes over a resident far form reads its file again, and the feature replaces the far
// material of the 64-texel levels with one of the 128-texel levels, with no warning.
TEST_F(FarRepresentationGpu, ALargerBudgetReplacesTheFarMaterialOfAResidentFarFormWithLargerMaps)
{
    m_Services->GetViewLodPolicy().SetDensityBudget(1.0f);
    NamedFarForm farForm(m_Model, s_Workspace / (GUID::Generate().ToString() + ".gefar"));
    const auto update = [this, &farForm](RenderGraph::RGFrame&) { farForm.Feature.Update(*m_Services); };
    RunFramesWhile([&farForm] { return !farForm.IsResident(); }, update, kBakeBudget, false);
    ASSERT_EQ(ResidentFarFormMapBytes(), NamedFarFormMapBytes(64u))
        << "the far form is not resident with 64-texel levels";
    const TextureHandle oldMap0 = FarFormMap(*m_Services, farForm, FarFormMaterial::kMap0Slot);

    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines);
        m_Services->GetViewLodPolicy().SetDensityBudget(0.25f);
        RunFramesWhile([] { return ResidentFarFormMapBytes() != NamedFarFormMapBytes(128u); }, update, kBakeBudget,
                       false);
        Logger::Log::Flush();
    }

    const TextureHandle newMap0 = FarFormMap(*m_Services, farForm, FarFormMaterial::kMap0Slot);
    EXPECT_EQ(ResidentFarFormMapBytes(), NamedFarFormMapBytes(128u))
        << "the far form is not resident with 128-texel levels";
    EXPECT_TRUE(newMap0.IsValid() && newMap0 != oldMap0) << "the far material still holds the 64-texel map";
    EXPECT_TRUE(std::none_of(lines.begin(), lines.end(), [](const std::string& line)
                             { return line.find("Impostors:") != std::string::npos; }))
        << "the replacement logged a warning";
}

namespace
{

// The tile clamp test's camera: near, so the start UV of the card's outer pixels runs past the frame on every
// side, and the card fits inside its tile.
constexpr float kClampTestDistanceRadii = 3.0f;
constexpr float kClampTestTanHalfFov = 0.6f;
constexpr uint32 kClampTestTile = 64;
// The frame that the tile clamp test looks at: inside the grid, so a neighbor frame lies on every side.
constexpr uint32 kClampTestColumn = 1;
constexpr uint32 kClampTestRow = 2;
// Frame (column, row) is RGB (base + step * column, base + step * row, base): neighbor frames differ by one step.
constexpr uint8 kFrameColorBase = 40;
constexpr uint8 kFrameColorStep = 60;
// A sample that differs from its frame's color by more than this, in any channel, reads another frame.
constexpr int kFrameColorTolerance = 3;
// The stored depth of the plane through the sphere's center: 0 is the sphere's front, 255 its back.
constexpr uint8 kCenterPlaneDepthByte = 128;

// One RGBA8 atlas level of `layout` at `level`, every frame one solid color; map 0 stores `coverage`, map 1 stores
// `storedDepth`, and with `meanZMap` the level is map 2 (z of the mean normal 1).
std::vector<uint8> SolidFramesLevel(const FarFormLayout& layout, uint32 level, bool colorMap, bool meanZMap,
                                    uint8 storedDepth, uint8 coverage)
{
    const uint32 frameSide = layout.FrameSize >> level;
    const uint32 side = layout.FrameCount * frameSide;
    std::vector<uint8> rgba(static_cast<std::size_t>(side) * side * 4u);
    for (uint32 y = 0; y < side; ++y)
        for (uint32 x = 0; x < side; ++x)
        {
            uint8* texel = rgba.data() + (static_cast<std::size_t>(y) * side + x) * 4u;
            const uint32 column = x / frameSide;
            const uint32 row = y / frameSide;
            // Map 1: x and y of a mean normal toward the frame's eye (0.5 is zero), the stored depth, roughness 1.
            // Map 2: occlusion 0.5 and z of that normal, 1.
            texel[0] = colorMap ? static_cast<uint8>(kFrameColorBase + kFrameColorStep * column) : uint8(128);
            texel[1] = colorMap ? static_cast<uint8>(kFrameColorBase + kFrameColorStep * row)
                                : (meanZMap ? uint8(255) : uint8(128));
            texel[2] = colorMap ? kFrameColorBase : storedDepth;
            texel[3] = colorMap ? coverage : uint8(255);
        }
    return rgba;
}

// The maps of `layout` with every frame one solid color at every level, of coverage `coverage` over 255 and at
// `storedDepth`, encoded as the bake encodes them, with no map 3. Empty maps when the encoder fails.
FarFormMaps SolidFrameMaps(const FarFormLayout& layout, uint8 storedDepth = kCenterPlaneDepthByte,
                           uint8 coverage = 255u)
{
    FarFormMaps maps;
    for (uint32 level = 0; level < layout.MipCount; ++level)
        for (Vector<Vector<uint8>>* map : {&maps.Map0, &maps.Map1, &maps.Map2})
        {
            TextureCookMipLevel source;
            source.Bytes =
                SolidFramesLevel(layout, level, map == &maps.Map0, map == &maps.Map2, storedDepth, coverage);
            source.Width = source.Height = (layout.FrameCount * layout.FrameSize) >> level;
            std::vector<uint8> bytes;
            std::string error;
            const TextureCookOutput output = map == &maps.Map2 ? TextureCookOutput::BC5 : TextureCookOutput::BC7;
            if (!CompressTextureCookLevel(source, false, output, 0u, bytes, error))
                return {};
            map->emplace_back(bytes.begin(), bytes.end());
        }
    return maps;
}

} // namespace

// The tile clamp keeps every read of a frame inside its tile. Each frame of the maps is one solid color, and the
// card is seen from the center of one frame, so it shows that frame alone. The near camera moves the start UV of
// the card's outer pixels past the frame on every side: a read that leaves the tile takes a neighbor's color.
TEST_F(FarRepresentationGpu, TheTileClampKeepsEveryReadInsideItsFrame)
{
    const FarFormLayout layout = SmallLayout();
    const FarFormMaps maps = SolidFrameMaps(layout);
    ASSERT_EQ(maps.Map0.size(), layout.MipCount) << "the BC7 encoder failed";
    std::string error;
    const std::unique_ptr<FarFormMaterial> farMaterial =
        FarFormMaterial::Create(*m_Services, m_Model, 3u, FarFormMaterialUse::Check, layout, maps, error);
    ASSERT_NE(farMaterial, nullptr) << error;
    MeshGPURegistry& registry = m_Services->GetMeshGPURegistry();
    const GUID card = GUID::Generate();
    ASSERT_TRUE(registry.RegisterSubmesh({card, 0u}, PrimitiveGenerator::GeneratePlaneSpriteUv()).IsValid());

    const float distance = kClampTestDistanceRadii * layout.SphereRadius;
    const float nearPlane = distance - kCheckDepthMarginRadii * layout.SphereRadius;
    const float farPlane = distance + kCheckDepthMarginRadii * layout.SphereRadius;
    Rendering::CameraData camera{};
    camera.view = Mathematics::Matrix4x4::Identity();
    camera.proj =
        Mathematics::MakePerspectiveLH_ZO_ReverseZ(2.0f * std::atan(kClampTestTanHalfFov), 1.0f, nearPlane, farPlane);
    camera.viewProj = camera.proj;
    SetCameraEye(camera, Mathematics::WorldPosition::FromVector3(Mathematics::Vector3(0.0f, 0.0f, 0.0f)));
    const CameraId cameraId = m_Services->Views().AllocateCamera("FarClampTest.Camera");
    const ViewId viewId = m_Services->Views().AllocateView("FarClampTest.View", cameraId, ViewPurpose::UtilityCapture,
                                                           ViewParticipation::OnDemand);
    m_Services->Views().SetCameraData(cameraId, camera, {nearPlane, farPlane});

    CheckCaptureSetup setup;
    setup.View = viewId;
    setup.Camera = camera;
    setup.NearPlane = nearPlane;
    setup.FarPlane = farPlane;
    setup.Tile = kClampTestTile;
    setup.Models = {FarMatchModelMatrix(
        FarFrameAxesFor(FarFrameDirection(kClampTestColumn, kClampTestRow, layout.FrameCount)), layout, distance)};
    setup.Winding = FarCaptureWinding(*m_Services, setup.Models.front());
    RenderServices& services = *m_Services;
    const Vector<CheckPartSource> sources = {{card, 0u, farMaterial->GetGuid(), 0u}};
    RunFramesWhile([&services, &sources, &setup] { return !FindCheckCaptureParts(services, sources, {}, setup); },
                   [](RenderGraph::RGFrame&) {}, kBakeBudget);
    ASSERT_TRUE(FindCheckCaptureParts(services, sources, {}, setup)) << "the far material's capture variant was not "
                                                                        "ready within the budget";

    // Row 0 of the capture holds no reference part; row 1 holds the card.
    CheckCaptureReadback readback;
    IDevice& device = *m_Device;
    RunFramesWhile([&readback] { return readback.Pending(); },
                   [&device, &services, &setup, &readback](RenderGraph::RGFrame& frame)
                   { DeclareCheckCapture(frame, device, services, setup, readback); },
                   kBakeBudget);
    m_Services->Views().ReleaseView(viewId);
    m_Services->Views().ReleaseCamera(cameraId);
    ASSERT_TRUE(readback.ReadBack) << "the capture did not read back";
    ASSERT_FALSE(readback.RecordFailed->load()) << "the card's draw did not record";

    const uint32 atlasSide = layout.FrameCount * layout.FrameSize;
    std::vector<uint8> atlas;
    ASSERT_TRUE(DecodeBlockPayloadRGBA8(::GameEngine::TextureFormat::BC7, atlasSide, atlasSide, maps.Map0[0].data(),
                                        maps.Map0[0].size(), atlas));
    const uint32 centerX = kClampTestColumn * layout.FrameSize + layout.FrameSize / 2u;
    const uint32 centerY = kClampTestRow * layout.FrameSize + layout.FrameSize / 2u;
    const uint8* expected = atlas.data() + (static_cast<std::size_t>(centerY) * atlasSide + centerX) * 4u;

    uint32 covered = 0, wrong = 0;
    std::string firstWrong;
    const uint32 width = readback.Color.width;
    for (uint32 y = kClampTestTile; y < 2u * kClampTestTile; ++y)
        for (uint32 x = 0; x < kClampTestTile; ++x)
        {
            const uint8* sample = readback.Color.pixels.data() + (static_cast<std::size_t>(y) * width + x) * 4u;
            if (sample[3] == 0u)
                continue;
            ++covered;
            const bool same = std::abs(sample[0] - expected[0]) <= kFrameColorTolerance &&
                              std::abs(sample[1] - expected[1]) <= kFrameColorTolerance &&
                              std::abs(sample[2] - expected[2]) <= kFrameColorTolerance;
            if (!same && wrong++ == 0u)
                firstWrong = std::format("sample ({}, {}) is ({}, {}, {}), and the frame is ({}, {}, {})", x,
                                         y - kClampTestTile, sample[0], sample[1], sample[2], expected[0], expected[1],
                                         expected[2]);
        }
    EXPECT_GT(covered, kClampTestTile * kClampTestTile / 4u) << "the card covers too little of its tile to test";
    EXPECT_EQ(wrong, 0u) << wrong << " of " << covered << " covered samples read another frame; " << firstWrong;
}

// The quad reads map 2: a plane whose occlusion map is 0.25, baked, then its quad drawn through its far material in the
// capture shape from the frame that faces the plane. The capture writes the surface's occlusion, so the quad's covered
// samples hold about 0.25: within three steps of 8 bits (the BC5 encode, the blend of three frames, the target).
TEST_F(FarRepresentationGpu, TheQuadReadsTheOcclusionOfItsFarForm)
{
    constexpr uint8 kOcclusion = 64;
    constexpr int kOcclusionTolerance = 3;
    // The capture of a newly made far material can miss its variant once; the bake and the check draw such a pass
    // again, and so does this test, a few times at most.
    constexpr int kCaptureAttempts = 4;
    constexpr uint32 kSide = 16;
    const std::vector<uint8> gray(kSide * kSide * 4u, kOcclusion);
    const GUID occlusion = RegisterPngTexture(Image::EncodePng(gray, kSide, kSide));
    ASSERT_FALSE(occlusion.IsNull());
    MaterialDocument document = CardDocument(1.0f);
    document.properties["roughness"] = 0.85f;
    document.textures["aoMap"] = occlusion.ToString();
    const GUID material = RegisterMaterial(document);
    FarRepresentationBaker baker(*m_Services, nullptr);
    const FarBakeRequest request = MakeRequest(material, s_Workspace / "occlusion-quad.gefar");
    baker.Request(request);
    RunFrames(baker, material);
    ASSERT_EQ(baker.GetState(m_Model, request.Combination), FarBakeState::Baked)
        << baker.GetFailure(m_Model, request.Combination);
    FarFormFile file;
    ASSERT_EQ(ReadFarFormFile(request.Output, m_Model, request.Combination, &request.Key, file), FarFormStatus::Hit);

    std::string error;
    const std::unique_ptr<FarFormMaterial> farMaterial =
        FarFormMaterial::Create(*m_Services, m_Model, 6u, FarFormMaterialUse::Check, file.Layout, file.Maps, error);
    ASSERT_NE(farMaterial, nullptr) << error;
    MeshGPURegistry& registry = m_Services->GetMeshGPURegistry();
    const GUID card = GUID::Generate();
    ASSERT_TRUE(registry.RegisterSubmesh({card, 0u}, PrimitiveGenerator::GeneratePlaneSpriteUv()).IsValid());

    const FarFormLayout& layout = file.Layout;
    const float distance = kClampTestDistanceRadii * layout.SphereRadius;
    const float nearPlane = distance - kCheckDepthMarginRadii * layout.SphereRadius;
    const float farPlane = distance + kCheckDepthMarginRadii * layout.SphereRadius;
    Rendering::CameraData camera{};
    camera.view = Mathematics::Matrix4x4::Identity();
    camera.proj =
        Mathematics::MakePerspectiveLH_ZO_ReverseZ(2.0f * std::atan(kClampTestTanHalfFov), 1.0f, nearPlane, farPlane);
    camera.viewProj = camera.proj;
    SetCameraEye(camera, Mathematics::WorldPosition::FromVector3(Mathematics::Vector3(0.0f, 0.0f, 0.0f)));
    const CameraId cameraId = m_Services->Views().AllocateCamera("FarOcclusionTest.Camera");
    const ViewId viewId = m_Services->Views().AllocateView("FarOcclusionTest.View", cameraId,
                                                           ViewPurpose::UtilityCapture, ViewParticipation::OnDemand);
    m_Services->Views().SetCameraData(cameraId, camera, {nearPlane, farPlane});

    // The frame (0, 0) faces the plane (TheBakeShowsTheCardFromTheFrameThatFacesIt).
    CheckCaptureSetup setup;
    setup.View = viewId;
    setup.Camera = camera;
    setup.NearPlane = nearPlane;
    setup.FarPlane = farPlane;
    setup.Tile = kClampTestTile;
    setup.Models = {FarMatchModelMatrix(FarFrameAxesFor(FarFrameDirection(0u, 0u, layout.FrameCount)), layout, distance)};
    setup.Winding = FarCaptureWinding(*m_Services, setup.Models.front());
    RenderServices& services = *m_Services;
    const Vector<CheckPartSource> sources = {{card, 0u, farMaterial->GetGuid(), 0u}};
    const GUID farGuid = farMaterial->GetGuid();
    RunFramesWhile([&services, &sources, &setup, farGuid]
                   { return !FindCheckCaptureParts(services, sources, {farGuid}, setup); },
                   [](RenderGraph::RGFrame&) {}, kBakeBudget);
    ASSERT_TRUE(FindCheckCaptureParts(services, sources, {farGuid}, setup)) << "the far material was not ready";

    CheckCaptureReadback readback;
    IDevice& device = *m_Device;
    for (int attempt = 0; attempt < kCaptureAttempts; ++attempt)
    {
        readback = CheckCaptureReadback{};
        RunFramesWhile([&readback] { return readback.Pending(); },
                       [&device, &services, &setup, &readback](RenderGraph::RGFrame& frame)
                       { DeclareCheckCapture(frame, device, services, setup, readback); },
                       kBakeBudget);
        if (readback.ReadBack && !readback.RecordFailed->load())
            break;
    }
    m_Services->Views().ReleaseView(viewId);
    m_Services->Views().ReleaseCamera(cameraId);
    ASSERT_TRUE(readback.ReadBack) << "the capture did not read back";
    ASSERT_FALSE(readback.RecordFailed->load()) << "the quad's draw did not record";

    // Row 1 of the capture holds the quad; the Surface target's third channel is the surface's occlusion.
    uint32 covered = 0;
    double sum = 0.0;
    const uint32 width = readback.Color.width;
    for (uint32 y = kClampTestTile; y < 2u * kClampTestTile; ++y)
        for (uint32 x = 0; x < kClampTestTile; ++x)
        {
            const std::size_t sample = (static_cast<std::size_t>(y) * width + x) * 4u;
            if (readback.Color.pixels[sample + 3u] == 0u)
                continue;
            ++covered;
            sum += readback.Surface.pixels[sample + 2u];
        }
    ASSERT_GT(covered, kClampTestTile * kClampTestTile / 16u) << "the quad covers too little of its tile to test";
    const double mean = sum / covered;
    RecordProperty("QuadOcclusion", std::format("{:.2f} of 255 over {} samples", mean, covered));
    EXPECT_NEAR(mean, kOcclusion, kOcclusionTolerance) << "the quad does not read the far form's occlusion";
}

// The bench tree baked, then its quad in the capture shape against `referenceLevel` (each part's switch level
// without one), at its switch size, from `directions`; the record holds M1 to M4 and the covered share. With
// GE_FAR_MATCH_IMAGE_DIR set, the image pairs of the worst M2 and M3 go there, named from `imageStem`.
void FarRepresentationGpu::ScoreBenchTreeCard(std::optional<uint32> referenceLevel,
                                              const Vector<Mathematics::Vector3>& directions,
                                              const std::string& imageStem, Vector<FarMatchScore>& scores)
{
    std::vector<ForestBench::TreeLevel> levels;
    for (uint32 level = 0; level < ForestBench::kTreeLevelCount; ++level)
        levels.push_back(ForestBench::BuildTreeLevel(kBenchTreeSeed, level));
    const Vector<Mesh> meshes = {BenchTreePartMesh(levels, false), BenchTreePartMesh(levels, true)};
    const GUID tree = GUID::Generate();
    MeshGPURegistry& registry = m_Services->GetMeshGPURegistry();
    for (uint32 submesh = 0; submesh < meshes.size(); ++submesh)
        ASSERT_TRUE(registry.RegisterSubmesh({tree, submesh}, meshes[submesh]).IsValid());
    const GUID barkTexture = RegisterPngTexture(ForestBench::MakeBarkTexturePng(kBenchBarkTextureSeed));
    const GUID leafTexture =
        RegisterPngTexture(ForestBench::MakeLeafTexture(kBenchLeafTextureSeed, kBenchLeafCoverage).Png);
    ASSERT_FALSE(barkTexture.IsNull() || leafTexture.IsNull()) << "a bench texture did not register";
    const GUID bark = RegisterMaterial(BenchMaterialDocument(barkTexture, false));
    const GUID leaves = RegisterMaterial(BenchMaterialDocument(leafTexture, true));

    // The switch size and the frame size of the far form, as the editor's bake measures them.
    ModelAsset asset(tree, "bench_tree.glb");
    asset.SetMeshesForTest(meshes);
    FarBakeRequest request;
    request.Model = tree;
    request.Combination.Materials = {bark, leaves};
    const FarFormSwitch farSwitch = MeasureFarFormSwitch(asset, request.Combination);
    ASSERT_GT(farSwitch.SizePx, 0.0f);
    RecordProperty("Triangles", std::to_string(farSwitch.Triangles));
    RecordProperty("SwitchSizePx", std::to_string(farSwitch.SizePx));
    RecordProperty("FrameSize", std::to_string(farSwitch.FrameSize));

    request.SwitchSizePx = farSwitch.SizePx;
    request.Parts = {FarBakePart{0u, bark}, FarBakePart{1u, leaves}};
    request.Layout.FrameCount = kFarFormFrameCount;
    request.Layout.FrameSize = farSwitch.FrameSize;
    request.Layout.MipCount = FarFormMipCount(request.Layout.FrameSize);
    FitBenchSphere(meshes, request.Layout);
    uint32 partLevels[2] = {};
    for (uint32 submesh = 0; submesh < 2u; ++submesh)
    {
        const MeshGPUEntry* entry = registry.Find(registry.FindHandle({tree, submesh}));
        ASSERT_NE(entry, nullptr);
        partLevels[submesh] = referenceLevel.value_or(FarSwitchLevel(
            *entry, request.Layout, Mathematics::Matrix4x4::Identity(), request.SwitchSizePx, request.Levels));
    }
    RecordProperty("ReferenceLevels", std::format("bark {}, leaves {}", partLevels[0], partLevels[1]));
    const uint64 identity = ComputeFarIdentityHash(tree, request.Combination);
    request.Key = {identity, 1u, 2u,
                   ComputeFarConfigHash(request.Layout, 0u, 0u, kFarMatchLadder, FarLevelReference{})};
    request.Output = s_Workspace / "bench-tree.gefar";
    {
        JobSystem::WorkStealingThreadPool& pool = EngineCore::GetInstance().GetJobSystem();
        TextureCookWorkers workers(pool, std::make_shared<AssetDecodeGate>(pool.GetWorkerCount(), 0, [] {}));
        FarRepresentationBaker baker(*m_Services, &workers);
        baker.Request(request);
        RunFramesWhile([&baker, &request] { return !IsSettled(baker.GetState(request.Model, request.Combination)); },
                       [&baker](RenderGraph::RGFrame& frame) { baker.DeclareFrame(frame); }, kFullBakeBudget);
        ASSERT_EQ(baker.GetState(tree, request.Combination), FarBakeState::Baked)
            << baker.GetFailure(tree, request.Combination);
    }
    FarFormFile file;
    ASSERT_EQ(ReadFarFormFile(request.Output, tree, request.Combination, &request.Key, file), FarFormStatus::Hit);
    RecordBenchTreeSwitchSizes(file.Match);

    std::string error;
    const std::unique_ptr<FarFormMaterial> farMaterial =
        FarFormMaterial::Create(*m_Services, tree, identity, FarFormMaterialUse::Check, file.Layout, file.Maps, error);
    ASSERT_NE(farMaterial, nullptr) << error;
    const GUID card = GUID::Generate();
    ASSERT_TRUE(registry.RegisterSubmesh({card, 0u}, PrimitiveGenerator::GeneratePlaneSpriteUv()).IsValid());

    // The camera of the design's check (2f), as the bake's check makes it: perspective, aimed at the sphere's
    // center from the distance at which the sphere spans the switch size in the reference view; each image is a
    // tile of 2S x 2S samples that the sphere's diameter spans.
    const uint32 sizePx = static_cast<uint32>(std::lround(farSwitch.SizePx));
    const FarMatchView view = MakeFarMatchView(file.Layout.SphereRadius, sizePx);
    const uint32 tile = view.Tile;
    const CameraId cameraId = m_Services->Views().AllocateCamera("FarMatchTest.Camera");
    const ViewId viewId = m_Services->Views().AllocateView("FarMatchTest.View", cameraId, ViewPurpose::UtilityCapture,
                                                           ViewParticipation::OnDemand);
    m_Services->Views().SetCameraData(cameraId, view.Camera, {view.NearPlane, view.FarPlane});

    Vector<FarFrameAxes> axes;
    Vector<Mathematics::Matrix4x4> models;
    for (const Mathematics::Vector3& direction : directions)
    {
        axes.push_back(FarFrameAxesFor(direction.Normalize()));
        models.push_back(FarMatchModelMatrix(axes.back(), file.Layout, view.Distance));
    }

    // Every capture variant resident: the two bench materials at the reference level and the far material on
    // the card.
    CheckCaptureSetup setup;
    setup.View = viewId;
    setup.Camera = view.Camera;
    setup.NearPlane = view.NearPlane;
    setup.FarPlane = view.FarPlane;
    setup.Tile = tile;
    setup.Models = models;
    setup.Winding = FarCaptureWinding(*m_Services, models.front());
    RenderServices& services = *m_Services;
    const Vector<CheckPartSource> sources = {{tree, 0u, bark, partLevels[0]},
                                             {tree, 1u, leaves, partLevels[1]},
                                             {card, 0u, farMaterial->GetGuid(), 0u}};
    RunFramesWhile([&services, &sources, &setup, bark, leaves]
                   { return !FindCheckCaptureParts(services, sources, {bark, leaves}, setup); },
                   [](RenderGraph::RGFrame&) {}, kBakeBudget);
    ASSERT_TRUE(FindCheckCaptureParts(services, sources, {bark, leaves}, setup))
        << "a capture variant or a texture was not ready within the budget";
    ASSERT_EQ(setup.Parts[0].Entry->lodCount, ForestBench::kTreeLevelCount) << "the authored chain did not upload";
    for (std::size_t part = 0; part < 2u; ++part)
        ASSERT_NE(setup.Parts[part].DrawMaterial->GetBindlessTextureIndex(HashStringId("albedoMap")),
                  m_Services->Textures().DefaultWhiteBindlessIndex())
            << "the bench texture of part " << part << " did not bind: the bake would measure white cards";

    // One pass: row 0 holds the reference of each direction, row 1 its candidate.
    CheckCaptureReadback readback;
    IDevice& device = *m_Device;
    RunFramesWhile([&readback] { return readback.Pending(); },
                   [&device, &services, &setup, &readback](RenderGraph::RGFrame& frame)
                   { DeclareCheckCapture(frame, device, services, setup, readback); },
                   kBakeBudget);
    ASSERT_TRUE(readback.ReadBack) << "the capture did not read back";
    ASSERT_FALSE(readback.RecordFailed->load()) << "a draw of the capture did not record";
    m_Services->Views().ReleaseView(viewId);
    m_Services->Views().ReleaseCamera(cameraId);

    const FarCaptureSamples samples{readback.Color.pixels, readback.NormalDepth.pixels, readback.Surface.pixels,
                                    readback.Color.width};
    uint32 worstOverlap = 0, worstLuminance = 0;
    uint64 candidateCovered = 0, referenceCovered = 0;
    scores.clear();
    for (uint32 index = 0; index < directions.size(); ++index)
    {
        scores.push_back(ScoreFarMatch(ResolveFarCapture(samples, index * tile, 0u, sizePx, axes[index]),
                                       ResolveFarCapture(samples, index * tile, tile, sizePx, axes[index])));
        const FarMatchScore& score = scores.back();
        candidateCovered += score.CandidateCovered;
        referenceCovered += score.ReferenceCovered;
        RecordProperty(std::format("Direction{:02}", index), DescribeScore(directions[index], score));
        if (score.Overlap < scores[worstOverlap].Overlap)
            worstOverlap = index;
        if (std::fabs(score.LuminanceDifference()) > std::fabs(scores[worstLuminance].LuminanceDifference()))
            worstLuminance = index;
    }
    RecordProperty("CoveredShare", std::format("card {} against mesh {}: {:.4f}", candidateCovered, referenceCovered,
                                               referenceCovered > 0u ? static_cast<double>(candidateCovered) /
                                                                           static_cast<double>(referenceCovered)
                                                                     : 0.0));
    RecordProperty("WorstOverlapDirection", static_cast<int>(worstOverlap));
    RecordProperty("WorstLuminanceDirection", static_cast<int>(worstLuminance));
    if (const char* imageDir = std::getenv("GE_FAR_MATCH_IMAGE_DIR"))
        for (const auto& [measure, index] : {std::pair{"overlap", worstOverlap}, std::pair{"luminance", worstLuminance}})
            for (uint32 row = 0; row < 2u; ++row)
            {
                const FarResolvedImage image = ResolveFarCapture(samples, index * tile, row * tile, sizePx, axes[index]);
                const fs::path path =
                    fs::path(imageDir) / std::format("{}-worst-{}-direction{:02}-{}.png", imageStem, measure, index,
                                                     row == 0u ? "reference" : "candidate");
                EXPECT_TRUE(Image::WritePngFile(path, ResolvedImagePixels(image), image.Size, image.Size)) << path;
            }
}

// The render rule: the card against the levels that it is baked from, the levels of the switch, at its switch size,
// from the 30 directions of the design's rule. A card that reads a wrong frame, or moves its UV from a start far from
// the surface, fails it.
TEST_F(FarRepresentationGpu, TheFarCardMatchesTheLevelsOfTheSwitchFromTheThirtyDirections)
{
    const Vector<Mathematics::Vector3> directions = RenderTestDirections();
    Vector<FarMatchScore> scores;
    ScoreBenchTreeCard(std::nullopt, directions, "switch", scores);
    ASSERT_EQ(scores.size(), directions.size());
    for (uint32 index = 0; index < directions.size(); ++index)
    {
        const FarMatchScore& score = scores[index];
        EXPECT_GE(score.Overlap, kRenderRuleOverlap) << "direction " << index << ": " << DescribeScore(directions[index], score);
        EXPECT_LE(std::fabs(score.LuminanceDifference()), kRenderRuleLuminance)
            << "direction " << index << ": " << DescribeScore(directions[index], score);
    }
}

// The card against the bench tree's coarsest level, at the same size, from the same 30 directions. The record
// holds M1 to M4 per direction and the covered share, and nothing is asserted on them.
TEST_F(FarRepresentationGpu, TheFarCardAgainstTheCoarsestLevelIsRecorded)
{
    const Vector<Mathematics::Vector3> directions = RenderTestDirections();
    Vector<FarMatchScore> scores;
    ScoreBenchTreeCard(ForestBench::kTreeLevelCount - 1u, directions, "coarsest", scores);
    ASSERT_EQ(scores.size(), directions.size());
}

// The bench tree's bark at the whole tree's switch and sphere, at the default level inputs. Its switch level is the
// trunk alone (Bark_LOD3), so no side frame shows a branch: each frame across the trunk spans the trunk's width only.
TEST_F(FarRepresentationGpu, TheBakeShowsNoBranchThatTheLevelOfTheSwitchDrops)
{
    std::vector<ForestBench::TreeLevel> levels;
    for (uint32 level = 0; level < ForestBench::kTreeLevelCount; ++level)
        levels.push_back(ForestBench::BuildTreeLevel(kBenchTreeSeed, level));
    const Vector<Mesh> meshes = {BenchTreePartMesh(levels, false), BenchTreePartMesh(levels, true)};
    const GUID tree = GUID::Generate();
    MeshGPURegistry& registry = m_Services->GetMeshGPURegistry();
    for (uint32 submesh = 0; submesh < meshes.size(); ++submesh)
        ASSERT_TRUE(registry.RegisterSubmesh({tree, submesh}, meshes[submesh]).IsValid());
    const GUID barkTexture = RegisterPngTexture(ForestBench::MakeBarkTexturePng(kBenchBarkTextureSeed));
    ASSERT_FALSE(barkTexture.IsNull());
    const GUID bark = RegisterMaterial(BenchMaterialDocument(barkTexture, false));

    ModelAsset asset(tree, "bench_tree.glb");
    asset.SetMeshesForTest(meshes);
    FarBakeRequest request;
    request.Model = tree;
    request.Combination.Materials = {bark, GUID::Null()};
    const FarFormSwitch farSwitch = MeasureFarFormSwitch(asset, FarCombination{{bark, GUID::Derive(tree, "leaves")}});
    ASSERT_GT(farSwitch.SizePx, 0.0f);
    request.SwitchSizePx = farSwitch.SizePx;
    request.Parts = {FarBakePart{0u, bark}};
    request.Layout.FrameCount = kFarFormFrameCount;
    request.Layout.FrameSize = farSwitch.FrameSize;
    request.Layout.MipCount = FarFormMipCount(request.Layout.FrameSize);
    FitBenchSphere(meshes, request.Layout);
    request.Key = {ComputeFarIdentityHash(tree, request.Combination), 1u, 2u,
                   ComputeFarConfigHash(request.Layout, 0u, 0u, kFarMatchLadder, FarLevelReference{})};
    request.Output = s_Workspace / "bench-bark.gefar";
    FarRepresentationBaker baker(*m_Services, nullptr);
    BakeToTheEnd(baker, request);
    ASSERT_EQ(baker.GetState(tree, request.Combination), FarBakeState::Baked) << baker.GetFailure(tree, request.Combination);
    FarFormFile file;
    ASSERT_EQ(ReadFarFormFile(request.Output, tree, request.Combination, &request.Key, file), FarFormStatus::Hit);
    const uint32 side = file.Layout.FrameCount * file.Layout.FrameSize;
    std::vector<uint8> rgba;
    ASSERT_TRUE(DecodeBlockPayloadRGBA8(::GameEngine::TextureFormat::BC7, side, side, file.Maps.Map0[0].data(),
                                        file.Maps.Map0[0].size(), rgba));

    // The trunk's width across any horizontal axis: the diagonal of the box of the last level, in X and Z.
    Mathematics::AABB trunk = Mathematics::AABB::Empty();
    for (const Vertex& vertex : meshes[0].ExtraLODVertices.back())
        trunk.Expand(VertexPosition(vertex));
    const float trunkWidth = std::hypot(trunk.max.x - trunk.min.x, trunk.max.z - trunk.min.z);
    const float texel = 2.0f * file.Layout.SphereRadius / static_cast<float>(file.Layout.FrameSize);
    RecordProperty("SwitchSizePx", std::to_string(farSwitch.SizePx));
    RecordProperty("TrunkWidthM", std::to_string(trunkWidth));
    float widest = 0.0f;
    uint32 sideFrames = 0;
    for (uint32 row = 0; row < file.Layout.FrameCount; ++row)
        for (uint32 column = 0; column < file.Layout.FrameCount; ++column)
        {
            if (std::fabs(FarFrameDirection(column, row, file.Layout.FrameCount).y) > 0.35f)
                continue;
            ++sideFrames;
            uint32 first = file.Layout.FrameSize, last = 0;
            for (uint32 y = 0; y < file.Layout.FrameSize; ++y)
                for (uint32 x = 0; x < file.Layout.FrameSize; ++x)
                {
                    const std::size_t texelIndex =
                        static_cast<std::size_t>(row * file.Layout.FrameSize + y) * side + column * file.Layout.FrameSize + x;
                    if (rgba[texelIndex * 4u + 3u] < 128u)
                        continue;
                    first = std::min(first, x);
                    last = std::max(last, x);
                }
            if (first <= last)
                widest = std::max(widest, static_cast<float>(last - first + 1u) * texel);
        }
    RecordProperty("WidestSideFrameM", std::to_string(widest));
    ASSERT_GT(sideFrames, 0u);
    EXPECT_LE(widest, trunkWidth + 2.0f * texel) << "a side frame shows a branch that the trunk level does not draw";
}

// The switch level of each bench part follows the project's level inputs (FarLevelReferenceOf). At the default
// Triangle Density Limit of 1 the bark draws level 3 (the trunk), at 0.25 level 2 (with branches); the leaves draw
// level 3 at both. A switch size of 0 takes the last level.
TEST_F(FarRepresentationGpu, TheLevelOfTheSwitchFollowsTheProjectsLevelInputs)
{
    std::vector<ForestBench::TreeLevel> levels;
    for (uint32 level = 0; level < ForestBench::kTreeLevelCount; ++level)
        levels.push_back(ForestBench::BuildTreeLevel(kBenchTreeSeed, level));
    const Vector<Mesh> meshes = {BenchTreePartMesh(levels, false), BenchTreePartMesh(levels, true)};
    const GUID tree = GUID::Generate();
    MeshGPURegistry& registry = m_Services->GetMeshGPURegistry();
    for (uint32 submesh = 0; submesh < meshes.size(); ++submesh)
        ASSERT_TRUE(registry.RegisterSubmesh({tree, submesh}, meshes[submesh]).IsValid());
    ModelAsset asset(tree, "bench_tree.glb");
    asset.SetMeshesForTest(meshes);
    const FarFormSwitch farSwitch =
        MeasureFarFormSwitch(asset, FarCombination{{GUID::Derive(tree, "bark"), GUID::Derive(tree, "leaves")}});
    FarFormLayout layout;
    FitBenchSphere(meshes, layout);
    const Mathematics::Matrix4x4 node = Mathematics::Matrix4x4::Identity();
    struct Case
    {
        float DensityLimit;
        uint32 Bark;
        uint32 Leaves;
    };
    for (const Case& expected :
         {Case{LodProjectSettings::kDefaultLodDensityBudget, 3u, 3u}, Case{kLodDensityBudgetHigh, 2u, 3u}})
    {
        m_Services->GetViewLodPolicy().SetDensityBudget(expected.DensityLimit);
        const FarLevelReference reference = FarLevelReferenceOf(*m_Services);
        uint32 picked[2] = {};
        for (uint32 submesh = 0; submesh < meshes.size(); ++submesh)
        {
            const MeshGPUEntry* entry = registry.Find(registry.FindHandle({tree, submesh}));
            ASSERT_NE(entry, nullptr);
            ASSERT_EQ(entry->lodCount, ForestBench::kTreeLevelCount);
            picked[submesh] = FarSwitchLevel(*entry, layout, node, farSwitch.SizePx, reference);
            EXPECT_EQ(FarSwitchLevel(*entry, layout, node, 0.0f, reference), entry->lodCount - 1u)
                << "submesh " << submesh;
        }
        RecordProperty(std::format("Limit{}", expected.DensityLimit),
                       std::format("switch {} px: bark level {}, leaves level {}", farSwitch.SizePx, picked[0],
                                   picked[1]));
        EXPECT_EQ(picked[0], expected.Bark) << "Triangle Density Limit " << expected.DensityLimit;
        EXPECT_EQ(picked[1], expected.Leaves) << "Triangle Density Limit " << expected.DensityLimit;
    }
    m_Services->GetViewLodPolicy().SetDensityBudget(LodProjectSettings::kDefaultLodDensityBudget);

    // A built game draws its Game view with that class's error budget override, so the reference reads it: an
    // override of a quarter is the reference of a global error budget a quarter as large.
    constexpr float kQuarterPercent = 25.0f;
    const float budgetPx = m_Services->GetLODErrorBudgetPx();
    m_Services->SetLODViewBudgetOverride(ViewPurpose::Game, LodViewBudgetOverride{true, kQuarterPercent});
    const FarLevelReference overridden = FarLevelReferenceOf(*m_Services);
    m_Services->SetLODViewBudgetOverride(ViewPurpose::Game, LodViewBudgetOverride{});
    m_Services->SetLODErrorBudgetPx(kQuarterPercent / 100.0f * budgetPx);
    const FarLevelReference quarter = FarLevelReferenceOf(*m_Services);
    m_Services->SetLODErrorBudgetPx(budgetPx);
    EXPECT_TRUE(overridden == quarter) << "the reference ignores the Game view's error budget override";
}

namespace
{

// A placed far model in a world of its own: a root named "Tree 7" at (10, 0, 5) with the far mark and a level bias,
// and two parts on the root's frame that draw the fixture's card mesh. `partOffset` moves the second part away from
// the root. AddPlacement places the model once more.
struct FarPlacementWorld
{
    FarPlacementWorld(const GUID& model, MeshGPUHandle mesh, const NamedFarForm& farForm, float partOffset = 0.0f)
    {
        AddPlacement(model, mesh, farForm, "Tree 7", RootAt(10.0f), partOffset);
        Root = Results.front().first;
        Parts = Results.front().second.Parts;
    }

    // The transform of a root at (x, 0, 5), unturned and unscaled.
    static Components::Transform RootAt(float x)
    {
        return Components::Transform::FromTRS(Mathematics::WorldPosition{x, 0.0f, 5.0f}, Mathematics::Quaternion{},
                                              Mathematics::Vector3{1.0f, 1.0f, 1.0f});
    }

    // A root named `name` with `transform` and its two parts, and its formed result after the results of the roots
    // placed before it (the results stay in root order).
    void AddPlacement(const GUID& model, MeshGPUHandle mesh, const NamedFarForm& farForm, const char* name,
                      const Components::Transform& transform, float partOffset)
    {
        ECS::Entity root = World.Create();
        root.Set(transform);
        root.Set(Components::LODGroup{-1.0f});
        root.Set(Components::FarRepresentation{});
        root.Set(Components::MakeName(name));
        Vector<ECS::EntityHandle> parts;
        for (const float offset : {0.0f, partOffset})
        {
            ECS::Entity part = World.Create();
            part.Set(Components::Transform::FromTRS(Mathematics::WorldPosition{offset, 0.0f, 0.0f},
                                                    Mathematics::Quaternion{}, Mathematics::Vector3{1.0f, 1.0f, 1.0f}));
            part.Set(Components::Parent{root.GetHandle()});
            Components::MeshRenderer renderer{};
            renderer.meshGpuHandleId = static_cast<uint64>(mesh);
            renderer.RenderLayers = Rendering::RenderLayerMask::Default();
            part.Set(renderer);
            parts.push_back(part.GetHandle());
        }
        World.ProcessCommands();
        Hierarchy.Update(World, 0.0f);

        FarPlacementResult result;
        result.Model = model;
        result.Placement.State = FarPlacementState::Formed;
        result.Placement.Combination = farForm.Combination;
        result.Identity = farForm.Identity;
        result.Admitted = true;
        result.Parts = parts;
        Results.emplace_back(root.GetHandle(), std::move(result));
    }

    // Moves `part` to (x, 0, 0) in its root's frame; FinishEdit runs the hierarchy.
    void MovePart(ECS::EntityHandle part, float x)
    {
        *World.GetComponentForWrite<Components::Transform>(part) = Components::Transform::FromTRS(
            Mathematics::WorldPosition{x, 0.0f, 0.0f}, Mathematics::Quaternion{}, Mathematics::Vector3{1.0f, 1.0f, 1.0f});
    }

    // Gives every part of the first root the shadow casting `casting`.
    void SetPartsCasting(Components::ShadowCasting casting)
    {
        for (const ECS::EntityHandle part : Parts)
            World.GetComponentForWrite<Components::MeshRenderer>(part)->shadowCasting = casting;
        World.ProcessCommands();
    }

    // Applies the moves of one edit and runs the hierarchy.
    void FinishEdit()
    {
        World.ProcessCommands();
        Hierarchy.Update(World, 0.0f);
    }

    // Gives the root a uniform `scale` at its place and runs the hierarchy.
    void ScaleRoot(float scale)
    {
        Components::Transform* transform = World.GetComponentForWrite<Components::Transform>(Root);
        *transform = Components::Transform::FromTRS(transform->GetPosition(), Mathematics::Quaternion{},
                                                    Mathematics::Vector3{scale, scale, scale});
        World.ProcessCommands();
        Hierarchy.Update(World, 0.0f);
    }

    // Moves the root to (x, 0, 5) and runs the hierarchy, as a drag of the root does.
    void MoveRoot(float x)
    {
        *World.GetComponentForWrite<Components::Transform>(Root) = Components::Transform::FromTRS(
            Mathematics::WorldPosition{x, 0.0f, 5.0f}, Mathematics::Quaternion{}, Mathematics::Vector3{1.0f, 1.0f, 1.0f});
        World.ProcessCommands();
        Hierarchy.Update(World, 0.0f);
    }

    ECS::World World;
    TransformHierarchySystem Hierarchy;
    ECS::EntityHandle Root;
    Vector<ECS::EntityHandle> Parts;
    Vector<std::pair<ECS::EntityHandle, FarPlacementResult>> Results;
};

// The live GPUScene rows that draw `meshIndex`.
Vector<GPUInstance> RowsDrawing(RenderServices& services, uint32 meshIndex)
{
    Vector<GPUInstance> rows;
    for (const GPUInstance& row : services.GetGPUScene()->GetInstances())
        if (row.meshIndex == meshIndex)
            rows.push_back(row);
    return rows;
}

} // namespace

// The draw of a resident far form (design 4a to 4f): one far row on the root's frame with the quad row, far material,
// sphere and root's bias, a static caster because its parts cast; each part bound to a grouped row of its mesh with the
// same far terms, the far form's sphere in its frame and the root's bias.
TEST_F(FarRepresentationGpu, APlacementWhoseFarFormIsResidentDrawsOneFarRowAndBindsItsParts)
{
    NamedFarForm farForm(m_Model, s_Workspace / (GUID::Generate().ToString() + ".gefar"));
    RunFramesWhile([&] { return !farForm.IsResident(); },
                   [&](RenderGraph::RGFrame&) { farForm.Feature.Update(*m_Services); }, kBakeBudget, false);
    const auto* draw = FarRepresentationTestAccess::DrawOf(farForm.Feature, farForm.Identity);
    ASSERT_NE(draw, nullptr) << "a resident far form has no draw";
    MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    const MeshGPUEntry* quad = meshes.Find(draw->QuadRow);
    ASSERT_NE(quad, nullptr);
    const GPUMesh quadRow = m_Services->GetGPUScene()->GetMeshes()[quad->gpuMeshIndex];
    EXPECT_NE(quadRow.lodFlags & GE_LOD_FAR_QUAD_BIT, 0u);
    EXPECT_EQ(quadRow.farTerms, draw->FarTerms);
    // The file's anchor of 91 px at the ladder's budget of 0.25 gives sqrt(triangles / pi) = 91 / 2 * 0.5.
    EXPECT_EQ(draw->FarTerms & 0xFFFFu, Mathematics::FloatToHalf(22.75f));
    // The file's match record has no ladder, so the far form matches up to its anchor: a match radius of 91 / 2 px.
    EXPECT_EQ(draw->FarTerms >> 16u, Mathematics::FloatToHalf(45.5f)) << "the match half of the far terms";
    EXPECT_FLOAT_EQ(quadRow.boundingRadius, 2.0f);

    const MeshGPUHandle partMesh = meshes.FindHandle({m_Model, 0u});
    FarPlacementWorld placed(m_Model, partMesh, farForm);
    FarDrawGroups groups(*m_Services);
    groups.Update(placed.World, placed.Results, 1u, farForm.Feature);

    const Vector<GPUInstance> farRows = RowsDrawing(*m_Services, quad->gpuMeshIndex);
    ASSERT_EQ(farRows.size(), 1u) << "one far row per placement";
    const GPUInstance& farRow = farRows.front();
    EXPECT_EQ(farRow.materialIndex, draw->DrawMaterial->GetGpuSceneMaterialIndex());
    EXPECT_FLOAT_EQ(farRow.boundingRadius, 2.0f);
    EXPECT_FLOAT_EQ(farRow.boundingCenter.x, 10.0f);
    EXPECT_FLOAT_EQ(farRow.boundingCenter.z, 5.0f);
    EXPECT_FLOAT_EQ(farRow.lodBias, -1.0f);
    EXPECT_NE(farRow.flags & Rendering::kInstanceFlagCastsShadows, 0u) << "a far row of casting parts casts nothing";
    EXPECT_EQ(farRow.flags & Rendering::kInstanceFlagShadowDynamic, 0u) << "a far row is a dynamic caster";

    for (const ECS::EntityHandle part : placed.Parts)
    {
        const InstanceRowOverride* binding = groups.Overrides().Find(part);
        ASSERT_NE(binding, nullptr);
        EXPECT_NE(binding->Mesh, partMesh);
        const MeshGPUEntry* grouped = meshes.Find(binding->Mesh);
        ASSERT_NE(grouped, nullptr);
        EXPECT_EQ(m_Services->GetGPUScene()->GetMeshes()[grouped->gpuMeshIndex].farTerms, draw->FarTerms);
        EXPECT_EQ(binding->FarRadius, 2.0f) << "a part on its root's frame takes the far row's sphere bytes";
        EXPECT_EQ(binding->FarLodBias, -1.0f);
    }
}

// A far row casts only when a part of its placement casts: with every part's Shadow Casting off, the far row casts
// nothing, and a cascade that draws the far form draws no shadow for the placement.
TEST_F(FarRepresentationGpu, AFarRowWhosePartsCastNothingCastsNothing)
{
    NamedFarForm farForm(m_Model, s_Workspace / (GUID::Generate().ToString() + ".gefar"));
    RunFramesWhile([&] { return !farForm.IsResident(); },
                   [&](RenderGraph::RGFrame&) { farForm.Feature.Update(*m_Services); }, kBakeBudget, false);
    const auto* draw = FarRepresentationTestAccess::DrawOf(farForm.Feature, farForm.Identity);
    ASSERT_NE(draw, nullptr) << "a resident far form has no draw";
    const MeshGPUEntry* quad = m_Services->GetMeshGPURegistry().Find(draw->QuadRow);
    ASSERT_NE(quad, nullptr);

    FarPlacementWorld placed(m_Model, m_Services->GetMeshGPURegistry().FindHandle({m_Model, 0u}), farForm);
    placed.SetPartsCasting(Components::ShadowCasting::Off);
    FarDrawGroups groups(*m_Services);
    groups.Update(placed.World, placed.Results, 1u, farForm.Feature);

    const Vector<GPUInstance> farRows = RowsDrawing(*m_Services, quad->gpuMeshIndex);
    ASSERT_EQ(farRows.size(), 1u);
    EXPECT_EQ(farRows.front().flags & Rendering::kInstanceFlagCastsShadows, 0u);
}

// A bound part's mesh row keeps its own center, radius and level scale; only its far decision gets the far form's
// sphere and the root's bias of -1. The row's own sphere and bias: ExtractionFastPathTest's row override test.
TEST_F(FarRepresentationGpu, ANearPartOfAFarPlacementKeepsTheSphereBiasAndLevelScaleOfItsOwnRow)
{
    NamedFarForm farForm(m_Model, s_Workspace / (GUID::Generate().ToString() + ".gefar"));
    RunFramesWhile([&] { return !farForm.IsResident(); },
                   [&](RenderGraph::RGFrame&) { farForm.Feature.Update(*m_Services); }, kBakeBudget, false);
    ASSERT_TRUE(farForm.IsResident());
    MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    const MeshGPUHandle partMesh = meshes.FindHandle({m_Model, 0u});
    const MeshGPUEntry* own = meshes.Find(partMesh);
    ASSERT_NE(own, nullptr);
    // A copy: a grouped row's registration may move the registry's entries.
    const GPUMesh ownRow = m_Services->GetGPUScene()->GetMeshes()[own->gpuMeshIndex];
    FarPlacementWorld placed(m_Model, partMesh, farForm);
    FarDrawGroups groups(*m_Services);
    groups.Update(placed.World, placed.Results, 1u, farForm.Feature);

    for (const ECS::EntityHandle part : placed.Parts)
    {
        const InstanceRowOverride* binding = groups.Overrides().Find(part);
        ASSERT_NE(binding, nullptr);
        const MeshGPUEntry* grouped = meshes.Find(binding->Mesh);
        ASSERT_NE(grouped, nullptr);
        const GPUMesh& groupedRow = m_Services->GetGPUScene()->GetMeshes()[grouped->gpuMeshIndex];
        EXPECT_EQ(groupedRow.boundingCenter.x, ownRow.boundingCenter.x) << "the near part takes the far form's center";
        EXPECT_EQ(groupedRow.boundingCenter.y, ownRow.boundingCenter.y) << "the near part takes the far form's center";
        EXPECT_EQ(groupedRow.boundingCenter.z, ownRow.boundingCenter.z) << "the near part takes the far form's center";
        EXPECT_EQ(groupedRow.boundingRadius, ownRow.boundingRadius) << "the near part takes the far form's radius";
        EXPECT_EQ(groupedRow.lodCoverageScale, ownRow.lodCoverageScale)
            << "the near part's row scales its coverage from the far form's radius";
        EXPECT_EQ(binding->FarRadius, 2.0f) << "the far decision reads the far form's sphere";
        EXPECT_EQ(binding->FarLodBias, -1.0f) << "the far decision reads the root's bias";
    }
}

// The lit quad's scene drawn through the engine's own frame: the far row of a resident far form, a caster row and a
// shadow-casting sun, with the shadow factor debug view. Frames run until the quad covers the center pixel and the
// caster shows, then kLitQuadSettleFrames more; the last frame is read.
LitFarQuad FarRepresentationGpu::RenderLitFarQuad()
{
    const ScopedStagedShaderLoads stagedShaders;
    NamedFarForm farForm(m_Model, s_Workspace / (GUID::Generate().ToString() + ".gefar"), {}, {}, kLitQuadRadius, {},
                         [](FarFormFile& file)
                         {
                             file.Layout.FrameCount = kFarFormFrameCount;
                             file.Layout.FrameSize = kLitQuadFrameSize;
                             file.Layout.MipCount = FarFormMipCount(kLitQuadFrameSize);
                             file.Maps = SolidFrameMaps(file.Layout, kLitQuadStoredDepthByte);
                         });
    RunFramesWhile([&] { return !farForm.IsResident(); },
                   [&](RenderGraph::RGFrame&) { farForm.Feature.Update(*m_Services); }, kBakeBudget, false);
    if (!farForm.IsResident())
        return {};
    MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    FarPlacementWorld placed(m_Model, meshes.FindHandle({m_Model, 0u}), farForm);
    FarDrawGroups groups(*m_Services);
    const uint64 world = placed.World.GetWorldId();

    const Mathematics::Vector3 center = LitQuadSphereCenter();
    const Mathematics::Vector3 eye = center - Mathematics::Vector3(0.0f, 0.0f, kLitQuadEyeDistance);
    Rendering::CameraData camera{};
    camera.view = Mathematics::MakeLookAtLH(eye, center, Mathematics::Vector3(0.0f, 1.0f, 0.0f));
    camera.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(2.0f * std::atan(kLitQuadTanHalfFov), 1.0f,
                                                             kLitQuadNearPlane, kLitQuadFarPlane);
    camera.viewProj = camera.proj * camera.view;
    SetCameraEye(camera, Mathematics::WorldPosition::FromVector3(eye));
    const CameraId cameraId = m_Services->Views().AllocateCamera("FarLitQuad.Camera");
    m_Services->Views().SetCameraData(cameraId, camera, {kLitQuadNearPlane, kLitQuadFarPlane});
    const ViewId viewId = m_Services->Views().AllocateView("FarLitQuad.View", cameraId);
    m_Services->Views().SetViewWorldId(viewId, world);
    m_Services->Views().SetViewRenderLayerMask(viewId, Rendering::RenderLayerMask::Default());
    Rendering::ViewClearConfig clear{};
    clear.clearColor = true;
    clear.clearDepth = true;
    m_Services->Views().SetViewTargets(viewId, 0, 0, 0, clear);
    PostProcessSettings unitExposure{};
    unitExposure.Exposure = 1.0f;
    unitExposure.AutoExposureActive = false;
    m_Services->Views().SetViewPostProcessOverride(viewId, unitExposure);

    // The caster's row, on the sun ray through the stored point.
    const Mathematics::Vector3 storedPoint = eye + Mathematics::Vector3(0.0f, 0.0f, LitQuadStoredPointDistance());
    const Mathematics::Vector3 casterCenter = storedPoint - LitQuadSunDirection() * kLitQuadCasterDistance;
    const GUID casterModel = GUID::Generate();
    const MeshGPUHandle casterMesh =
        meshes.RegisterSubmesh({casterModel, 0u}, PrimitiveGenerator::GenerateSphere(kLitQuadCasterRadius));
    const Material* caster = m_Services->Materials().Registry().Find(RegisterMaterial(OpaqueShapeDocument()));
    const MeshGPUEntry* casterEntry = meshes.Find(casterMesh);
    if (caster == nullptr || casterEntry == nullptr)
        return {};
    const uint32 casterMaterialIndex = caster->GetGpuSceneMaterialIndex();
    const uint32 casterFlags = ComputeInstanceFlags(
        Components::ShadowCasting::On, true, true, m_Services->Materials().GetMaterialDepthClass(casterMaterialIndex),
        false, false, false, false, false, false, world);
    const Mathematics::Matrix4x4 casterMatrix = Mathematics::MakeTranslation(casterCenter);
    GPUInstance casterInstance;
    BuildGpuInstancePayload(casterInstance, casterMatrix, casterMatrix, true, Mathematics::Vector3(0.0f, 0.0f, 0.0f),
                            kLitQuadCasterRadius, casterEntry->gpuMeshIndex, casterMaterialIndex, casterFlags, 0.0f, 0.0f,
                            0u, 0u, 0, 0, 0, Rendering::RenderLayerMask::Default());
    const uint32 casterSlot = m_Services->GetGPUScene()->AddInstance(casterInstance);

    namespace Pipeline = ::GameEngine::Engine::Renderer::Pipeline;
    Pipeline::RenderPipelineNodeRegistry* registry = m_Services->Spine().GetPipelineNodeRegistry();
    if (registry == nullptr)
        return {};
    RenderPipelineAsset asset(GUID::Null(), fs::path("far_lit_quad.rendergraph"));
    const std::string_view pipelineJson = kLitQuadPipeline;
    const Vector<uint8> pipelineBytes(pipelineJson.begin(), pipelineJson.end());
    EXPECT_TRUE(asset.LoadFromData(pipelineBytes));
    Pipeline::RenderPipelineCompiler compiler;
    Pipeline::RenderPipelineBlueprint blueprint = compiler.Compile(asset, *registry);
    EXPECT_FALSE(blueprint.HasErrors());
    m_Services->EnsureFeature<ShadowMapRenderFeature>().SetDebugMode(ShadowDebugMode::ShadowFactor);
    m_Services->Spine().SetActiveRenderPipelineBlueprint(std::move(blueprint));

    ExtractedLight sun{};
    sun.type = Components::LightType::Directional;
    sun.castsLight = 1u;
    sun.castsShadows = 1u;
    sun.intensity = 3.0f;
    const Mathematics::Vector3 sunDirection = LitQuadSunDirection();
    sun.directionWS[0] = sunDirection.x;
    sun.directionWS[1] = sunDirection.y;
    sun.directionWS[2] = sunDirection.z;

    const auto [centerColumn, centerRow] = LitQuadPixelOf(center, eye);
    const auto [casterColumn, casterPixelRow] = LitQuadPixelOf(casterCenter, eye);
    LitFarQuad quad;
    FramePools pools(m_Device.get());
    RenderGraph::RGFrame frame(m_Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    Testing::ScopedPipelineFrame registration(m_Services->Spine(), frame);
    std::vector<WorldSubmissionRecord> casterRecords;
    int settled = 0;
    for (int index = 0; index < kLitQuadFrameLimit && settled <= kLitQuadSettleFrames; ++index)
    {
        frame.BeginFrame(static_cast<uint64_t>(index));
        m_Services->BeginWorldDrawFrame();
        m_Services->GetPerFrameWritePool().BeginFrame(static_cast<uint32_t>(index));
        farForm.Feature.Update(*m_Services);
        groups.Update(placed.World, placed.Results, 1u, farForm.Feature);
        casterRecords.clear();
        EmitSubmissions(casterRecords, ViewsOfWorld(*m_Services, world), casterMesh, caster, casterSlot, casterFlags,
                        Rendering::RenderLayerMask::Default());
        m_Services->SubmitWorldSubmissions(casterRecords);
        m_Services->BuildWorldBatchKeys();
        m_Services->Materials().FinalizeFrameBuffers();
        m_Services->SubmitLight(world, sun);
        m_Services->WriteViewLightBuffer(viewId);

        const RenderGraph::RGTexture color = frame.ImportPersistentTexture(
            "FarLitQuad.Color", LitQuadTargetDesc(Rendering::TextureFormat::RGBA8_UNORM, TextureUsage::RenderTarget));
        const RenderGraph::RGTexture depth = frame.ImportPersistentTexture(
            "FarLitQuad.Depth", LitQuadTargetDesc(Rendering::TextureFormat::D32_FLOAT, TextureUsage::DepthStencil));
        const Pipeline::ViewTargetsRG target{viewId, color, depth, {}};
        RenderServices::FrameGraphBuildParamsRG buildParams{};
        buildParams.ViewTargets = std::span<const Pipeline::ViewTargetsRG>(&target, 1u);
        m_Services->Spine().BuildFrameGraph(frame, buildParams);
        const auto colorTicket = RequestTextureReadbackRG(m_Device.get(), frame, color, "FarLitQuad.ColorReadback");
        const auto depthTicket = RequestTextureReadbackRG(m_Device.get(), frame, depth, "FarLitQuad.DepthReadback");
        frame.MarkOutput(color);
        SubmitDeclaredFrame(frame);
        m_Device->WaitForIdle();
        m_Services->Materials().Variants().SubmitPendingVariantCompiles();
        m_Services->Materials().FlushAsyncMaterialCompiles();

        ViewReadbackResult colorImage{};
        ViewReadbackResult depthImage{};
        if (!colorTicket || !depthTicket || !colorTicket->TryGet(colorImage) || !depthTicket->TryGet(depthImage) ||
            colorImage.format != Rendering::TextureFormat::RGBA8_UNORM ||
            depthImage.format != Rendering::TextureFormat::D32_FLOAT)
            continue;
        const bool shows = LitQuadDepthAt(depthImage, centerColumn, centerRow) > 0.0f &&
                           LitQuadDepthAt(depthImage, casterColumn, casterPixelRow) > 0.0f;
        settled = shows ? settled + 1 : 0;
        quad.Rendered = shows;
        quad.CenterShadow = LitQuadWindowMean(colorImage, centerColumn, centerRow);
        quad.RaisedShadow = LitQuadWindowMean(colorImage, centerColumn, centerRow - kLitQuadRaisedWindowRows);
        quad.CenterDepth = LitQuadDepthAt(depthImage, centerColumn, centerRow);
    }
    m_Services->GetGPUScene()->RemoveInstance(casterSlot);
    groups.Clear();
    m_Services->Views().ReleaseView(viewId);
    m_Services->Views().ReleaseCamera(cameraId);
    return quad;
}

namespace
{

// The far frame's pipeline: the cascades up to `maxShadowDistance`, the camera prepass, its depth copy, the world pass
// and, with `taa`, the temporal resolve, whose output is then the frame's.
std::string FarFramePipeline(bool taa, float maxShadowDistance)
{
    constexpr const char* kTemporalResolve =
        R"json(,
    { "id": "TAA", "type": "TemporalAA", "input": "View.Color", "output": "HDRTemporalAA" })json";
    return std::format(R"json({{
  "schemaVersion": 2, "pipelineName": "{}",
  "passes": [
    {{ "id": "ViewParams", "type": "ViewParamsUpload" }},
    {{ "id": "CSM", "type": "ShadowMap", "buffer": "ShadowData", "maxShadowDistance": {} }},
    {{ "id": "Prepass", "type": "DepthPrepass", "clearDepthValue": 0.0 }},
    {{ "id": "DepthResolve", "type": "DepthResolve" }},
    {{ "id": "World", "type": "WorldRender", "keywords": ["ForwardPlus", "Instanced", "Shadows", "IBL"] }}{}
  ],
  "outputs": {{ "FinalColor": "{}" }}
}})json",
                       taa ? "FarFrame" : "FarFrameNoTaa", maxShadowDistance,
                       taa ? kTemporalResolve : "", taa ? "HDRTemporalAA" : "View.Resolve");
}

// The far form file's frames and maps for `setup`: the baked file's, or the lit quad's solid frames.
void WriteFarFrameMaps(const FarFrameSetup& setup, FarFormFile& file)
{
    if (setup.Baked)
    {
        file.Layout.FrameCount = setup.Baked->Layout.FrameCount;
        file.Layout.FrameSize = setup.Baked->Layout.FrameSize;
        file.Layout.MipCount = setup.Baked->Layout.MipCount;
        file.Layout.SphereCenter = setup.Baked->Layout.SphereCenter;
        file.Maps = setup.Baked->Maps;
        return;
    }
    file.Layout.FrameCount = kFarFormFrameCount;
    file.Layout.FrameSize = kLitQuadFrameSize;
    file.Layout.MipCount = FarFormMipCount(kLitQuadFrameSize);
    file.Maps = SolidFrameMaps(file.Layout, kLitQuadStoredDepthByte, setup.Coverage);
}

// Copies each cascade layer of the shadow array that `viewId` draws in `frame` out and asks for its readback. None when
// the view declared no cascade.
Vector<std::shared_ptr<RGReadbackTicket>> RequestCascadeReadbacks(IDevice* device, RenderServices& services,
                                                                  RenderGraph::RGFrame& frame, ViewId viewId)
{
    static constexpr const char* kCopyNames[kMaxShadowCascades] = {"FarFrame.Cascade0", "FarFrame.Cascade1",
                                                                   "FarFrame.Cascade2", "FarFrame.Cascade3"};
    Vector<std::shared_ptr<RGReadbackTicket>> tickets;
    const RenderGraph::RGTexture array = services.GetShadowMapArrayRG(frame, viewId);
    if (!array.IsValid())
        return tickets;
    const CascadedShadowConfig& config = services.EnsureFeature<ShadowMapRenderFeature>().GetConfig();
    TextureDesc layerDesc{};
    layerDesc.width = layerDesc.height = config.Resolution;
    layerDesc.depth = layerDesc.mipLevels = layerDesc.arrayLayers = layerDesc.sampleCount = 1;
    layerDesc.format = static_cast<uint32_t>(Rendering::TextureFormat::D32_FLOAT);
    layerDesc.usage =
        static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::TransferDst | TextureUsage::TransferSrc);
    for (uint32 layer = 0; layer < std::min(config.NumCascades, kMaxShadowCascades); ++layer)
    {
        const RenderGraph::RGTexture copy = frame.CreateTexture(kCopyNames[layer], layerDesc);
        frame.AddPass(
            kCopyNames[layer], 0,
            [array, copy, layer](RenderGraph::RGPassBuilder& pass)
            {
                pass.Read(array, RenderGraph::RGTextureRead::CopySrc,
                          RenderGraph::RGRange{.BaseLayer = layer, .LayerCount = 1});
                pass.Write(copy, RenderGraph::RGTextureWrite::CopyDst);
                pass.PreventCulling();
            },
            [array, copy, layer](RenderGraph::RGContext& context)
            { context.Cmd->CopyTextureLayer(context.GetTexture(array), layer, context.GetTexture(copy), 0); });
        tickets.push_back(RequestTextureReadbackRG(device, frame, copy, kCopyNames[layer]));
    }
    return tickets;
}

// The depths of every cascade layer that `tickets` read back, layer after layer; none when a readback is missing.
std::optional<Vector<float>> ReadCascadeDepths(const Vector<std::shared_ptr<RGReadbackTicket>>& tickets)
{
    if (tickets.empty())
        return std::nullopt;
    Vector<float> depths;
    for (const std::shared_ptr<RGReadbackTicket>& ticket : tickets)
    {
        ViewReadbackResult image{};
        if (!ticket || !ticket->TryGet(image) || image.format != Rendering::TextureFormat::D32_FLOAT)
            return std::nullopt;
        const std::size_t start = depths.size();
        depths.resize(start + image.pixels.size() / sizeof(float));
        std::memcpy(depths.data() + start, image.pixels.data(), (depths.size() - start) * sizeof(float));
    }
    return depths;
}

// The readback as linear RGBA: 8-bit channels over 255, half-float channels as floats.
Vector<Mathematics::Vector4> LinearPixels(const ViewReadbackResult& image)
{
    Vector<Mathematics::Vector4> pixels(static_cast<std::size_t>(image.width) * image.height);
    for (std::size_t index = 0; index < pixels.size(); ++index)
    {
        if (image.format == Rendering::TextureFormat::R16G16B16A16_FLOAT)
        {
            uint16 half[4];
            std::memcpy(half, image.pixels.data() + index * sizeof(half), sizeof(half));
            pixels[index] = Mathematics::Vector4(Mathematics::HalfToFloat(half[0]), Mathematics::HalfToFloat(half[1]),
                                                 Mathematics::HalfToFloat(half[2]), Mathematics::HalfToFloat(half[3]));
        }
        else
        {
            const uint8* texel = image.pixels.data() + index * 4u;
            pixels[index] = Mathematics::Vector4(texel[0] / 255.0f, texel[1] / 255.0f, texel[2] / 255.0f,
                                                 texel[3] / 255.0f);
        }
    }
    return pixels;
}

// The far frame's camera at `eye`, looking at `target` with +Y up.
Rendering::CameraData FarFrameCamera(const Mathematics::Vector3& eye, const Mathematics::Vector3& target)
{
    Rendering::CameraData camera{};
    camera.view = Mathematics::MakeLookAtLH(eye, target, Mathematics::Vector3(0.0f, 1.0f, 0.0f));
    camera.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(2.0f * std::atan(kLitQuadTanHalfFov), 1.0f,
                                                             kLitQuadNearPlane, kLitQuadFarPlane);
    camera.viewProj = camera.proj * camera.view;
    SetCameraEye(camera, Mathematics::WorldPosition::FromVector3(eye));
    return camera;
}

// A hash of the light view-projections of a view's cascades; 0 when the view has no fit.
uint64 LightMatrixHash(const CascadeFrameData* fit)
{
    if (fit == nullptr)
        return 0u;
    return Hashing::Fnv1a64(fit->LightVP, sizeof(Mathematics::Matrix4x4) * fit->NumCascades);
}

} // namespace

// The far row of the lit quad's far form and the shapes of `setup` drawn through the engine's own frame under TAA, with
// a still camera: frames run until the quad and the sphere show, then setup.SettleFrames more, then setup.KeptFrames
// that are kept.
FarFrames FarRepresentationGpu::RenderFarFrames(const FarFrameSetup& setup)
{
    const ScopedStagedShaderLoads stagedShaders;
    const float sphereRadius = setup.Baked ? setup.Baked->Layout.SphereRadius : kLitQuadRadius;
    NamedFarForm farForm(m_Model, s_Workspace / (GUID::Generate().ToString() + ".gefar"), {}, {}, sphereRadius, {},
                         [&setup](FarFormFile& file) { WriteFarFrameMaps(setup, file); });
    RunFramesWhile([&] { return !farForm.IsResident(); },
                   [&](RenderGraph::RGFrame&) { farForm.Feature.Update(*m_Services); }, kBakeBudget, false);
    if (!farForm.IsResident())
        return {};
    MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    const MeshGPUHandle partMesh = meshes.FindHandle({m_Model, 0u});
    FarPlacementWorld placed(m_Model, partMesh, farForm);
    if (!setup.PartsCast)
        placed.SetPartsCasting(Components::ShadowCasting::Off);
    if (setup.RootScale != 1.0f)
        placed.ScaleRoot(setup.RootScale);
    for (const FarFrameRoot& root : setup.MoreRoots)
        placed.AddPlacement(m_Model, partMesh, farForm, "Tree", FarFrameRootTransform(root), 0.0f);
    FarDrawGroups groups(*m_Services);
    const uint64 world = placed.World.GetWorldId();

    const Mathematics::Vector3 center = LitQuadSphereCenter();
    const Mathematics::Vector3 eye = center + setup.EyeDirection * setup.EyeDistance;
    const CameraId cameraId = m_Services->Views().AllocateCamera("FarFrame.Camera");
    m_Services->Views().SetCameraData(cameraId, FarFrameCamera(eye, center), {kLitQuadNearPlane, kLitQuadFarPlane});
    const ViewId viewId = m_Services->Views().AllocateView("FarFrame.View", cameraId);
    m_Services->Views().SetViewWorldId(viewId, world);
    m_Services->Views().SetViewRenderLayerMask(viewId, Rendering::RenderLayerMask::Default());
    Rendering::ViewClearConfig clear{};
    clear.clearColor = true;
    clear.clearColorValue = setup.Background;
    clear.clearDepth = true;
    m_Services->Views().SetViewTargets(viewId, 0, 0, 0, clear);
    PostProcessSettings unitExposure{};
    unitExposure.Exposure = 1.0f;
    unitExposure.AutoExposureActive = false;
    m_Services->Views().SetViewPostProcessOverride(viewId, unitExposure);
    // The suite's clock does not advance, so a crossfade would hold at its first weight: the frame draws without one.
    m_Services->GetViewLodPolicy().SetCrossfadeDuration(0.0f);
    m_Services->GetViewLodPolicy().SetGlobalBias(setup.GlobalLodBias);
    m_Services->GetViewLodPolicy().SetShadowCasterDetail(setup.ShadowCasterDetail);
    if (setup.Taa)
        m_Services->Views().SetViewAntiAliasing(viewId, true, AntiAliasingMode::TAA, kFarFrameJitterPhases);

    const Mathematics::Vector3 storedPoint = eye - setup.EyeDirection * LitQuadStoredPointDistance();
    const Mathematics::Vector3 casterCenter =
        setup.CasterCenter.value_or(storedPoint - setup.SunDirection * kLitQuadCasterDistance);
    const GUID casterModel = GUID::Generate();
    const MeshGPUHandle casterMesh =
        meshes.RegisterSubmesh({casterModel, 0u}, PrimitiveGenerator::GenerateSphere(kLitQuadCasterRadius));
    const Material* caster = m_Services->Materials().Registry().Find(RegisterMaterial(OpaqueShapeDocument()));
    const MeshGPUEntry* casterEntry = meshes.Find(casterMesh);
    if (caster == nullptr || casterEntry == nullptr)
        return {};
    const uint32 casterMaterialIndex = caster->GetGpuSceneMaterialIndex();
    const uint32 casterFlags = ComputeInstanceFlags(
        Components::ShadowCasting::On, true, true, m_Services->Materials().GetMaterialDepthClass(casterMaterialIndex),
        false, false, false, false, false, false, world);
    const Mathematics::Matrix4x4 casterMatrix = Mathematics::MakeTranslation(casterCenter);
    GPUInstance casterInstance;
    BuildGpuInstancePayload(casterInstance, casterMatrix, casterMatrix, true, Mathematics::Vector3(0.0f, 0.0f, 0.0f),
                            kLitQuadCasterRadius, casterEntry->gpuMeshIndex, casterMaterialIndex, casterFlags, 0.0f, 0.0f,
                            0u, 0u, 0, 0, 0, Rendering::RenderLayerMask::Default());
    const uint32 casterSlot = m_Services->GetGPUScene()->AddInstance(casterInstance);

    Vector<FarFrameSetup::Shape> shapes = setup.Shapes;
    if (!setup.FarQuadCasterOffsets.empty())
    {
        const MeshGPUHandle quadMesh =
            meshes.RegisterSubmesh({GUID::Generate(), 0u}, PrimitiveGenerator::GeneratePlaneSpriteUv());
        const GUID farMaterial = farForm.FarMaterial() ? farForm.FarMaterial()->GetGuid() : GUID::Null();
        if (farMaterial.IsNull())
            return {};
        for (const Mathematics::Vector3& offset : setup.FarQuadCasterOffsets)
        {
            FarFrameSetup::Shape farQuad;
            farQuad.Mesh = quadMesh;
            farQuad.Material = farMaterial;
            farQuad.Matrix = Mathematics::MakeTranslation(LitQuadSphereCenter() + offset);
            farQuad.BoundRadius = sphereRadius;
            shapes.push_back(farQuad);
        }
    }

    // The shapes' rows: the sphere's mesh under each shape's matrix, one opaque material each.
    struct ShapeRow
    {
        MeshGPUHandle Mesh{};
        const Material* Material = nullptr;
        uint32 Flags = 0;
        uint32 Slot = GPUScene::kInvalidInstanceIndex;
    };
    Vector<ShapeRow> shapeRows;
    for (const FarFrameSetup::Shape& shape : shapes)
    {
        GUID material = shape.Material;
        if (material.IsNull())
        {
            MaterialDocument document = OpaqueShapeDocument();
            document.properties["baseColor"] = std::vector<float>{shape.Color.x, shape.Color.y, shape.Color.z, 1.0f};
            material = RegisterMaterial(document);
        }
        ShapeRow row;
        row.Mesh = shape.Mesh.IsValid() ? shape.Mesh : casterMesh;
        row.Material = m_Services->Materials().Registry().Find(material);
        const MeshGPUEntry* entry = meshes.Find(row.Mesh);
        if (row.Material == nullptr || entry == nullptr)
            return {};
        const uint32 materialIndex = row.Material->GetGpuSceneMaterialIndex();
        row.Flags = ComputeInstanceFlags(shape.Casting, true, true,
                                         m_Services->Materials().GetMaterialDepthClass(materialIndex), false, false, false,
                                         false, false, false, world);
        GPUInstance instance;
        BuildGpuInstancePayload(instance, shape.Matrix, shape.Matrix, true, Mathematics::Vector3(0.0f, 0.0f, 0.0f),
                                shape.BoundRadius, entry->gpuMeshIndex, materialIndex, row.Flags, 0.0f, 0.0f, 0u, 0u, 0, 0,
                                0, Rendering::RenderLayerMask::Default());
        row.Slot = m_Services->GetGPUScene()->AddInstance(instance);
        shapeRows.push_back(row);
    }

    namespace Pipeline = ::GameEngine::Engine::Renderer::Pipeline;
    Pipeline::RenderPipelineNodeRegistry* registry = m_Services->Spine().GetPipelineNodeRegistry();
    if (registry == nullptr)
        return {};
    RenderPipelineAsset asset(GUID::Null(), fs::path("far_frame.rendergraph"));
    const std::string pipelineJson = FarFramePipeline(setup.Taa, setup.MaxShadowDistance);
    const Vector<uint8> pipelineBytes(pipelineJson.begin(), pipelineJson.end());
    EXPECT_TRUE(asset.LoadFromData(pipelineBytes));
    Pipeline::RenderPipelineCompiler compiler;
    Pipeline::RenderPipelineBlueprint blueprint = compiler.Compile(asset, *registry);
    EXPECT_FALSE(blueprint.HasErrors());
    m_Services->Spine().SetActiveRenderPipelineBlueprint(std::move(blueprint));

    ExtractedLight sun{};
    sun.type = Components::LightType::Directional;
    sun.castsLight = 1u;
    sun.castsShadows = setup.SunCastsShadows ? 1u : 0u;
    sun.intensity = setup.SunIntensity;
    sun.directionWS[0] = setup.SunDirection.x;
    sun.directionWS[1] = setup.SunDirection.y;
    sun.directionWS[2] = setup.SunDirection.z;

    FarFrames frames;
    frames.QuadPixel = LitQuadPixelOf(setup.ShownPoint.value_or(center), eye);
    frames.CasterPixel = LitQuadPixelOf(casterCenter, eye);
    FramePools pools(m_Device.get());
    RenderGraph::RGFrame frame(m_Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    Testing::ScopedPipelineFrame registration(m_Services->Spine(), frame);
    std::vector<WorldSubmissionRecord> casterRecords;
    Vector<float> lastCascades;
    uint32 shown = 0;
    const uint32 frameCount = setup.SettleFrames + setup.KeptFrames;
    ShadowMapRenderFeature& shadowFeature = m_Services->EnsureFeature<ShadowMapRenderFeature>();
    // Every frame sets the size: the services outlive the frame, and a size that one frame set holds until changed.
    shadowFeature.SetResolution(setup.ShadowResolution != 0u ? setup.ShadowResolution
                                                             : Rendering::DirectionalShadowProjectSettings::kDefaultResolution);
    for (int index = 0; index < kLitQuadFrameLimit && shown < frameCount; ++index)
    {
        if (setup.EyeStrafePerFrame.Length() > 0.0f)
        {
            const Mathematics::Vector3 strafe = setup.EyeStrafePerFrame * static_cast<float>(index);
            m_Services->Views().SetCameraData(cameraId, FarFrameCamera(eye + strafe, center + strafe),
                                              {kLitQuadNearPlane, kLitQuadFarPlane});
        }
        frame.BeginFrame(static_cast<uint64_t>(index));
        m_Services->BeginWorldDrawFrame();
        m_Services->GetPerFrameWritePool().BeginFrame(static_cast<uint32_t>(index));
        farForm.Feature.Update(*m_Services);
        if (setup.DrawFarRows)
            groups.Update(placed.World, placed.Results, 1u, farForm.Feature);
        casterRecords.clear();
        EmitSubmissions(casterRecords, ViewsOfWorld(*m_Services, world), casterMesh, caster, casterSlot, casterFlags,
                        Rendering::RenderLayerMask::Default());
        for (const ShapeRow& row : shapeRows)
            EmitSubmissions(casterRecords, ViewsOfWorld(*m_Services, world), row.Mesh, row.Material, row.Slot,
                            row.Flags, Rendering::RenderLayerMask::Default());
        m_Services->SubmitWorldSubmissions(casterRecords);
        m_Services->BuildWorldBatchKeys();
        m_Services->Materials().FinalizeFrameBuffers();
        m_Services->SubmitLight(world, sun);
        if (setup.Water)
            m_Services->SetWorldWaterLight(world, *setup.Water);
        m_Services->WriteViewLightBuffer(viewId);

        const RenderGraph::RGTexture color = frame.ImportPersistentTexture(
            "FarFrame.Color", LitQuadTargetDesc(Rendering::TextureFormat::RGBA8_UNORM, TextureUsage::RenderTarget));
        const RenderGraph::RGTexture depth = frame.ImportPersistentTexture(
            "FarFrame.Depth", LitQuadTargetDesc(Rendering::TextureFormat::D32_FLOAT, TextureUsage::DepthStencil));
        const Pipeline::ViewTargetsRG target{viewId, color, depth, {}};
        RenderServices::FrameGraphBuildParamsRG buildParams{};
        buildParams.ViewTargets = std::span<const Pipeline::ViewTargetsRG>(&target, 1u);
        if (setup.ReadsCascades)
            ShadowMapRenderFeatureTestAccess::DropCachedCascades(
                m_Services->EnsureFeature<ShadowMapRenderFeature>(), viewId);
        m_Services->Spine().BuildFrameGraph(frame, buildParams);
        const RenderServices::PipelineOutputRG output = m_Services->GetPipelineOutputRG(frame, viewId);
        const RenderGraph::RGTexture shownColor = output.Out.IsValid() ? output.Out : color;
        frame.RequireTransferUsage(shownColor, TextureUsage::TransferSrc);
        const auto colorTicket = RequestTextureReadbackRG(m_Device.get(), frame, shownColor, "FarFrame.ColorReadback");
        const auto depthTicket = RequestTextureReadbackRG(m_Device.get(), frame, depth, "FarFrame.DepthReadback");
        const Vector<std::shared_ptr<RGReadbackTicket>> cascadeTickets =
            setup.ReadsCascades ? RequestCascadeReadbacks(m_Device.get(), *m_Services, frame, viewId)
                                : Vector<std::shared_ptr<RGReadbackTicket>>{};
        frame.MarkOutput(shownColor);
        SubmitDeclaredFrame(frame);
        m_Device->WaitForIdle();
        m_Services->Materials().Variants().SubmitPendingVariantCompiles();
        m_Services->Materials().FlushAsyncMaterialCompiles();

        ViewReadbackResult colorImage{};
        ViewReadbackResult depthImage{};
        if (!colorTicket || !depthTicket || !colorTicket->TryGet(colorImage) || !depthTicket->TryGet(depthImage) ||
            depthImage.format != Rendering::TextureFormat::D32_FLOAT || colorImage.width != kLitQuadViewSide)
            continue;
        frames.Depth.resize(static_cast<std::size_t>(depthImage.width) * depthImage.height);
        std::memcpy(frames.Depth.data(), depthImage.pixels.data(), frames.Depth.size() * sizeof(float));
        std::optional<Vector<float>> cascades =
            setup.ReadsCascades ? ReadCascadeDepths(cascadeTickets) : std::nullopt;
        const CascadeShadowCache::StatsWindow cacheWindow =
            ShadowMapRenderFeatureTestAccess::ConsumeCascadeCacheStats(shadowFeature, viewId);
        const bool shows = frames.DepthAt(frames.CasterPixel) > 0.0f && frames.HoldsDepthNear(frames.QuadPixel) &&
                           (!setup.ReadsCascades || cascades.has_value());
        shown = shows ? shown + 1u : 0u;
        if (shown > setup.SettleFrames)
        {
            frames.Colors.push_back(LinearPixels(colorImage));
            frames.Depths.push_back(frames.Depth);
            frames.ContentVersions.push_back(m_Services->RenderContentVersion(world));
            if (setup.CountsCascadeRenders)
            {
                uint64 evaluations = 0;
                uint64 renders = 0;
                for (const CascadeShadowCache::Stats& cascade : cacheWindow.Cascades)
                {
                    evaluations += cascade.Evaluated;
                    renders += cascade.Evaluated - cascade.Skipped;
                }
                frames.CascadeEvaluations.push_back(evaluations);
                frames.CascadeRenders.push_back(renders);
                frames.LightMatrixHashes.push_back(LightMatrixHash(shadowFeature.GetCachedFrameData(viewId)));
            }
            if (cascades)
            {
                frames.CascadeTexelsWritten.push_back(static_cast<uint64>(
                    std::count_if(cascades->begin(), cascades->end(),
                                  [](float depth) { return depth != Rendering::ReverseZ::kClearFar; })));
                if (lastCascades.size() == cascades->size())
                {
                    uint64 changed = 0;
                    for (std::size_t texel = 0; texel < cascades->size(); ++texel)
                        changed += (*cascades)[texel] != lastCascades[texel] ? 1u : 0u;
                    frames.CascadeTexelsChanged.push_back(changed);
                }
                lastCascades = std::move(*cascades);
            }
        }
    }
    frames.Rendered = shown >= frameCount;
    frames.ShadowResolution = shadowFeature.GetConfig().Resolution;
    const CascadeFrameData* fit = shadowFeature.GetCachedFrameData(viewId);
    if (fit != nullptr && frames.ShadowResolution != 0u)
        frames.Cascade0Texel = 2.0f * fit->OrthoHalfExtent[0] / static_cast<float>(frames.ShadowResolution);
    if (fit != nullptr)
    {
        frames.CascadeCount = fit->NumCascades;
        std::copy_n(fit->SplitDistances, kMaxShadowCascades, frames.SplitDistances);
        std::copy_n(fit->LightVP, kMaxShadowCascades, frames.CascadeLightVP);
    }
    frames.LastCascades = std::move(lastCascades);
    if (const Rendering::CameraData* drawn = m_Services->Views().FindCameraData(cameraId))
        frames.NarrowedCascades = ShadowMapRenderFeatureTestAccess::NarrowedCascades(shadowFeature, viewId, *drawn);
    for (const ShapeRow& row : shapeRows)
        m_Services->GetGPUScene()->RemoveInstance(row.Slot);
    m_Services->GetGPUScene()->RemoveInstance(casterSlot);
    groups.Clear();
    m_Services->Views().ReleaseView(viewId);
    m_Services->Views().ReleaseCamera(cameraId);
    return frames;
}

namespace
{

// The still frames under TAA: the history converges over the settle frames, then the kept frames are compared.
constexpr uint32 kStillSettleFrames = 40u;
constexpr uint32 kStillKeptFrames = 12u;
// A pixel changed between two still frames when a channel moved by more than this many 8-bit levels.
constexpr float kStillChangeLevels = 2.0f;
// The half side of the window read about the sphere's center pixel; the sphere spans about 7 pixels of radius.
constexpr uint32 kStillWindowHalf = 10u;

// The coverage of a far form's half-covered and fully covered frames, over 255.
constexpr uint8 kHalfCoverage = 128u;
constexpr uint8 kFullCoverage = 255u;

// The lit scene of the still frames: the sun shines forward and down over the eye, a dark wall stands behind the far
// quad, a lit sphere stands to its right and thin bars to its left. The far form covers half of each pixel, so the
// wall shows through the dithered quad.
FarFrameSetup StillTaaSetup()
{
    FarFrameSetup setup;
    setup.Coverage = kHalfCoverage;
    setup.SunDirection = Mathematics::Vector3(0.2f, -0.6f, 0.77f).Normalize();
    setup.CasterCenter = LitQuadSphereCenter() + Mathematics::Vector3(6.0f, 0.0f, -2.0f);
    setup.SettleFrames = kStillSettleFrames;
    setup.KeptFrames = kStillKeptFrames;
    FarFrameSetup::Shape wall;
    wall.Matrix = Mathematics::MakeTranslation(LitQuadSphereCenter() + Mathematics::Vector3(0.0f, 0.0f, 6.0f)) *
                  Mathematics::MakeScale(Mathematics::Vector3(15.0f, 15.0f, 0.2f));
    wall.Color = Mathematics::Vector4(0.1f, 0.1f, 0.1f, 1.0f);
    setup.Shapes.push_back(wall);
    for (const float offset : {-7.5f, -6.5f, -5.5f, -4.5f})
    {
        FarFrameSetup::Shape bar;
        bar.Matrix = Mathematics::MakeTranslation(LitQuadSphereCenter() + Mathematics::Vector3(offset, 0.0f, -4.0f)) *
                     Mathematics::MakeScale(Mathematics::Vector3(0.02f, 4.0f, 0.02f));
        setup.Shapes.push_back(bar);
    }
    return setup;
}

// The pixels of the window about `pixel` that change by more than kStillChangeLevels between two kept frames, summed
// over every pair of frames in a row.
uint32 StillFrameChanges(const FarFrames& frames, std::pair<uint32, uint32> pixel)
{
    uint32 changed = 0;
    for (std::size_t frame = 1; frame < frames.Colors.size(); ++frame)
        for (uint32 y = pixel.second - kStillWindowHalf; y <= pixel.second + kStillWindowHalf; ++y)
            for (uint32 x = pixel.first - kStillWindowHalf; x <= pixel.first + kStillWindowHalf; ++x)
            {
                const Mathematics::Vector4 step = frames.ColorAt(frame, {x, y}) - frames.ColorAt(frame - 1u, {x, y});
                if (std::max({std::abs(step.x), std::abs(step.y), std::abs(step.z)}) * 255.0f > kStillChangeLevels)
                    ++changed;
            }
    return changed;
}

} // namespace

// A still view under TAA with a half-covered far quad in it stays still: the world's content holds from frame to
// frame, so the resolve holds the lit sphere and the quad's dithered pixels.
TEST_F(FarRepresentationGpu, AStillViewUnderTemporalAntiAliasingStaysStillWithAFarQuadInIt)
{
    const FarFrames frames = RenderFarFrames(StillTaaSetup());
    ASSERT_TRUE(frames.Rendered) << "the quad and the sphere did not both draw within the frame limit";
    ASSERT_EQ(frames.Colors.size(), kStillKeptFrames);
    const uint32 changed = StillFrameChanges(frames, frames.CasterPixel);
    const uint32 quadChanged = StillFrameChanges(frames, frames.QuadPixel);
    RecordProperty("ContentVersions", std::format("{}..{}", frames.ContentVersions.front(),
                                                  frames.ContentVersions.back()));
    RecordProperty("SphereChangedPixels", std::to_string(changed));
    RecordProperty("FarQuadChangedPixels", std::to_string(quadChanged));
    EXPECT_EQ(frames.ContentVersions.front(), frames.ContentVersions.back())
        << "the far quad changes the world's content in every still frame";
    EXPECT_EQ(changed, 0u) << "the sphere beside the far quad changes between still frames";
    EXPECT_EQ(quadChanged, 0u) << "the far quad's dithered pixels change between still frames";
}

namespace
{

// A tree with a thin trunk under a round canopy, in meters: the trunk is kTrunkHalfWidth wide on each side of the model's
// Y axis from kTrunkBottom to kTrunkTop, the canopy a sphere of kCanopyRadius at kCanopyCenterY. The far sphere has radius
// kTreeSphereRadius about the origin, and the trunk is under a fortieth of its diameter.
constexpr float kTrunkHalfWidth = 0.048f;
constexpr float kTrunkBottom = -1.88f;
constexpr float kTrunkTop = 0.12f;
constexpr float kCanopyRadius = 1.0f;
constexpr float kCanopyCenterY = 0.8f;
constexpr float kTreeSphereRadius = 2.0f;
// The trunk band read below the canopy: heights over the root, in meters.
constexpr float kTrunkBandTop = -0.4f;
constexpr float kTrunkBandBottom = -1.68f;
// The columns read about each trunk's center pixel, on each side.
constexpr uint32 kTrunkBandHalfColumns = 2u;
// Far enough that the drawn level holds the trunk in under half a texel: the sphere spans 16 pixels, about four texels
// of the bake's frames for each pixel.
constexpr float kThinTrunkEyeDistance = 32.0f;
// The roots beside the first, along +X, in meters.
constexpr float kTrunkRootSpacing = 6.0f;
// The thin-trunk frames clear to magenta.
constexpr ColorLinear kThinTrunkBackground{1.0f, 0.0f, 1.0f, 1.0f};

Mesh ThinTrunkTreeMesh()
{
    Mesh trunk = PrimitiveGenerator::GenerateCube(1.0f);
    Mesh canopy = PrimitiveGenerator::GenerateSphere(kCanopyRadius, kShapeSegments, kShapeRings);
    Mesh tree{};
    tree.Name = "ThinTrunkTree";
    Mathematics::AABB box = Mathematics::AABB::Empty();
    const float halfHeight = 0.5f * (kTrunkTop - kTrunkBottom);
    for (Vertex vertex : trunk.Vertices)
    {
        vertex.Position[0] *= kTrunkHalfWidth;
        vertex.Position[1] = vertex.Position[1] * halfHeight + kTrunkBottom + halfHeight;
        vertex.Position[2] *= kTrunkHalfWidth;
        box.Expand(Mathematics::Vector3(vertex.Position[0], vertex.Position[1], vertex.Position[2]));
        tree.Vertices.push_back(vertex);
    }
    tree.Indices = trunk.Indices;
    const uint32 base = static_cast<uint32>(tree.Vertices.size());
    for (Vertex vertex : canopy.Vertices)
    {
        vertex.Position[1] += kCanopyCenterY;
        box.Expand(Mathematics::Vector3(vertex.Position[0], vertex.Position[1], vertex.Position[2]));
        tree.Vertices.push_back(vertex);
    }
    for (const uint32 index : canopy.Indices)
        tree.Indices.push_back(base + index);
    const Mathematics::Vector3 low = box.min;
    const Mathematics::Vector3 high = box.max;
    tree.MinBounds[0] = low.x;
    tree.MinBounds[1] = low.y;
    tree.MinBounds[2] = low.z;
    tree.MaxBounds[0] = high.x;
    tree.MaxBounds[1] = high.y;
    tree.MaxBounds[2] = high.z;
    return tree;
}

// The roots of the thin-trunk frame: the first at the lit quad's sphere center, the others along +X.
Vector<float> ThinTrunkRootOffsets()
{
    return {-2.0f * kTrunkRootSpacing, -kTrunkRootSpacing, kTrunkRootSpacing, 2.0f * kTrunkRootSpacing};
}

// The far form's frame of the thin-trunk trees seen from kThinTrunkEyeDistance, without TAA: the far rows, or, with
// `treeMesh`, each tree's mesh at its root.
FarFrameSetup ThinTrunkSetup(const FarFormFile& file, MeshGPUHandle treeMesh, const GUID& material)
{
    FarFrameSetup setup;
    setup.Baked = file;
    setup.EyeDistance = kThinTrunkEyeDistance;
    for (const float offset : ThinTrunkRootOffsets())
        setup.MoreRoots.push_back({Mathematics::Vector3(offset, 0.0f, 0.0f)});
    setup.Taa = false;
    setup.Background = kThinTrunkBackground;
    setup.SunDirection = Mathematics::Vector3(0.2f, -0.6f, 0.77f).Normalize();
    // The lit sphere stands above the trees, out of the band.
    setup.CasterCenter = LitQuadSphereCenter() + Mathematics::Vector3(0.0f, 0.3f * kThinTrunkEyeDistance, 0.0f);
    setup.DrawFarRows = !treeMesh.IsValid();
    if (treeMesh.IsValid())
    {
        Vector<float> roots = ThinTrunkRootOffsets();
        roots.push_back(0.0f);
        for (const float offset : roots)
        {
            FarFrameSetup::Shape tree;
            tree.Mesh = treeMesh;
            tree.Material = material;
            tree.BoundRadius = kTreeSphereRadius;
            tree.Matrix = Mathematics::MakeTranslation(LitQuadSphereCenter() + Mathematics::Vector3(offset, 0.0f, 0.0f));
            setup.Shapes.push_back(tree);
        }
    }
    return setup;
}

// The pixels of the trunk bands that hold depth: kTrunkBandHalfColumns on each side of each trunk, over the band's rows.
// The trunk bands' pixels: those that hold depth, those whose color differs from the cleared background, and those
// that do one and not the other. The background is magenta, a color no lit tree pixel takes.
struct TrunkBand
{
    uint32 Depth = 0;
    uint32 Color = 0;
    uint32 Mismatched = 0;
};

// A pixel's color differs from the cleared background when a channel differs by more than this.
constexpr float kBackgroundColorFloor = 2.0f / 255.0f;

TrunkBand TrunkBandPixels(const FarFrames& frames)
{
    const Mathematics::Vector3 eye = LitQuadSphereCenter() - Mathematics::Vector3(0.0f, 0.0f, kThinTrunkEyeDistance);
    Vector<float> roots = ThinTrunkRootOffsets();
    roots.push_back(0.0f);
    TrunkBand band;
    const std::size_t last = frames.Colors.size() - 1u;
    for (const float offset : roots)
    {
        const Mathematics::Vector3 root = LitQuadSphereCenter() + Mathematics::Vector3(offset, 0.0f, 0.0f);
        const auto top = LitQuadPixelOf(root + Mathematics::Vector3(0.0f, kTrunkBandTop, 0.0f), eye);
        const auto bottom = LitQuadPixelOf(root + Mathematics::Vector3(0.0f, kTrunkBandBottom, 0.0f), eye);
        for (uint32 y = top.second; y <= bottom.second; ++y)
            for (uint32 x = top.first - kTrunkBandHalfColumns; x <= top.first + kTrunkBandHalfColumns; ++x)
            {
                const bool depth = frames.DepthAt({x, y}) > 0.0f;
                const Mathematics::Vector4 color = frames.ColorAt(last, {x, y});
                const bool shown = std::max({std::abs(color.x - kThinTrunkBackground.r),
                                             std::abs(color.y - kThinTrunkBackground.g),
                                             std::abs(color.z - kThinTrunkBackground.b)}) > kBackgroundColorFloor;
                band.Depth += depth ? 1u : 0u;
                band.Color += shown ? 1u : 0u;
                band.Mismatched += depth != shown ? 1u : 0u;
            }
    }
    return band;
}

} // namespace

// A far tree keeps a trunk thinner than half a texel of the level it draws at: the trunk bands of five far trees show
// at least half the pixels that the trees' meshes show there, and the pixels that show the far trunks are the pixels
// that hold their depth. The far form is the bake of a tree whose trunk is a fortieth of its sphere's diameter, drawn
// where each pixel spans about four texels of its frames.
TEST_F(FarRepresentationGpu, AFarTreeKeepsATrunkThinnerThanHalfATexel)
{
    const GUID material = RegisterMaterial(OpaqueShapeDocument());
    const FarBakeRequest request =
        RequestForModel(ThinTrunkTreeMesh(), material, kTreeSphereRadius, s_Workspace / "thin-trunk.gefar");
    FarRepresentationBaker baker(*m_Services, nullptr);
    BakeToTheEnd(baker, request);
    FarFormFile file;
    ASSERT_EQ(ReadFarFormFile(request.Output, request.Model, request.Combination, &request.Key, file),
              FarFormStatus::Hit);
    const MeshGPUHandle treeMesh = m_Services->GetMeshGPURegistry().FindHandle({request.Model, 0u});

    const FarFrames far = RenderFarFrames(ThinTrunkSetup(file, {}, material));
    const FarFrames mesh = RenderFarFrames(ThinTrunkSetup(file, treeMesh, material));
    ASSERT_TRUE(far.Rendered) << "the far trees did not draw within the frame limit";
    ASSERT_TRUE(mesh.Rendered) << "the mesh trees did not draw within the frame limit";
    const TrunkBand farBand = TrunkBandPixels(far);
    const TrunkBand meshBand = TrunkBandPixels(mesh);
    RecordProperty("FarTrunkPixels", std::format("{} with depth, {} shown", farBand.Depth, farBand.Color));
    RecordProperty("MeshTrunkPixels", std::format("{} with depth, {} shown", meshBand.Depth, meshBand.Color));
    ASSERT_GT(meshBand.Color, 0u) << "the mesh trees show no trunk in the band";
    EXPECT_GE(2u * farBand.Color, meshBand.Color) << "the far trees drop their trunks";
    EXPECT_EQ(farBand.Mismatched, 0u) << "the far trunks' depth and color cover different pixels";
}

// The quad is shadowed where its ray meets the stored depth: a caster stands between the sun and the stored point,
// and not between the sun and the card in front of the center. The center pixels read the caster's shadow; the
// pixels above them, out of that shadow, read lit.
TEST_F(FarRepresentationGpu, TheQuadIsShadowedWhereItsRayMeetsTheStoredDepth)
{
    const LitFarQuad quad = RenderLitFarQuad();
    ASSERT_TRUE(quad.Rendered) << "the quad and the caster did not both draw within the frame limit";
    RecordProperty("CenterShadowByte", std::format("{:.1f}", quad.CenterShadow));
    RecordProperty("RaisedShadowByte", std::format("{:.1f}", quad.RaisedShadow));
    EXPECT_GE(quad.RaisedShadow, kLitQuadLitByte) << "the quad out of the caster's shadow is not lit";
    EXPECT_LE(quad.CenterShadow, kLitQuadShadowedByte) << "the quad is lit in front of the caster's shadow";
}

// The quad writes the depth of the stored depth's point: at the center pixel, half a radius behind the sphere's
// center, within one step of the stored depth (the sphere's diameter over 255) along the ray.
TEST_F(FarRepresentationGpu, TheQuadWritesTheDepthOfTheStoredDepthsPoint)
{
    const LitFarQuad quad = RenderLitFarQuad();
    ASSERT_TRUE(quad.Rendered) << "the quad and the caster did not both draw within the frame limit";
    const float step = 2.0f * kLitQuadRadius / kStoredDepthLevels;
    RecordProperty("CenterDepth", std::format("{:.9g}", quad.CenterDepth));
    RecordProperty("StoredPointDepth", std::format("{:.9g}", LitQuadDepthOfDistance(LitQuadStoredPointDistance())));
    EXPECT_GE(quad.CenterDepth, LitQuadDepthOfDistance(LitQuadStoredPointDistance() + step))
        << "the quad's depth lies behind the stored point";
    EXPECT_LE(quad.CenterDepth, LitQuadDepthOfDistance(LitQuadStoredPointDistance() - step))
        << "the quad's depth lies in front of the stored point";
}

// A root moved after the far rows formed: its far row follows it in the next update, with no forming again.
TEST_F(FarRepresentationGpu, AFarRowFollowsItsRootWhenTheRootMoves)
{
    NamedFarForm farForm(m_Model, s_Workspace / (GUID::Generate().ToString() + ".gefar"));
    RunFramesWhile([&] { return FarRepresentationTestAccess::DrawOf(farForm.Feature, farForm.Identity) == nullptr; },
                   [&](RenderGraph::RGFrame&) { farForm.Feature.Update(*m_Services); }, kBakeBudget, false);
    const auto* draw = FarRepresentationTestAccess::DrawOf(farForm.Feature, farForm.Identity);
    ASSERT_NE(draw, nullptr);
    const uint32 quadIndex = m_Services->GetMeshGPURegistry().Find(draw->QuadRow)->gpuMeshIndex;
    FarPlacementWorld placed(m_Model, m_Services->GetMeshGPURegistry().FindHandle({m_Model, 0u}), farForm);
    FarDrawGroups groups(*m_Services);
    groups.Update(placed.World, placed.Results, 1u, farForm.Feature);
    ASSERT_EQ(RowsDrawing(*m_Services, quadIndex).size(), 1u);

    placed.MoveRoot(30.0f);
    groups.Update(placed.World, placed.Results, 1u, farForm.Feature);

    const Vector<GPUInstance> farRows = RowsDrawing(*m_Services, quadIndex);
    ASSERT_EQ(farRows.size(), 1u);
    EXPECT_FLOAT_EQ(farRows.front().boundingCenter.x, 30.0f) << "the far row stayed where the root was";
    EXPECT_EQ(farRows.front().transform.Data()[12], farRows.front().prevTransform.Data()[12])
        << "a far row draws no object motion: the movers pass cannot draw the quad that the surface turns";
}

// A part off its root's frame, inside the far form's sphere, is bound with the far form's sphere in its own frame:
// its row's far sphere in the world is the far row's.
TEST_F(FarRepresentationGpu, APartOffItsRootsFrameIsBoundWithTheSphereInItsFrame)
{
    NamedFarForm farForm(m_Model, s_Workspace / (GUID::Generate().ToString() + ".gefar"));
    RunFramesWhile([&] { return FarRepresentationTestAccess::DrawOf(farForm.Feature, farForm.Identity) == nullptr; },
                   [&](RenderGraph::RGFrame&) { farForm.Feature.Update(*m_Services); }, kBakeBudget, false);
    ASSERT_NE(FarRepresentationTestAccess::DrawOf(farForm.Feature, farForm.Identity), nullptr);
    FarPlacementWorld placed(m_Model, m_Services->GetMeshGPURegistry().FindHandle({m_Model, 0u}), farForm, 0.5f);
    FarDrawGroups groups(*m_Services);
    groups.Update(placed.World, placed.Results, 1u, farForm.Feature);

    const InstanceRowOverride* offset = groups.Overrides().Find(placed.Parts.back());
    ASSERT_NE(offset, nullptr) << "a part inside the sphere is bound";
    EXPECT_NEAR(offset->FarCenter.x, -0.5f, 1e-5f);
    EXPECT_NEAR(offset->FarCenter.y, 0.0f, 1e-5f);
    EXPECT_NEAR(offset->FarRadius, 2.0f, 1e-5f);
}

// A part hidden by the Scene View eye keeps its placement on its own rows: a far quad would show the hidden part.
TEST_F(FarRepresentationGpu, APlacementWithAPartHiddenInTheSceneViewDrawsAsToday)
{
    NamedFarForm farForm(m_Model, s_Workspace / (GUID::Generate().ToString() + ".gefar"));
    RunFramesWhile([&] { return FarRepresentationTestAccess::DrawOf(farForm.Feature, farForm.Identity) == nullptr; },
                   [&](RenderGraph::RGFrame&) { farForm.Feature.Update(*m_Services); }, kBakeBudget, false);
    const auto* draw = FarRepresentationTestAccess::DrawOf(farForm.Feature, farForm.Identity);
    ASSERT_NE(draw, nullptr);
    const uint32 quadIndex = m_Services->GetMeshGPURegistry().Find(draw->QuadRow)->gpuMeshIndex;
    FarPlacementWorld placed(m_Model, m_Services->GetMeshGPURegistry().FindHandle({m_Model, 0u}), farForm);
    placed.World.AddComponentImmediate(placed.Parts.back(), Components::SceneViewHidden{});
    FarDrawGroups groups(*m_Services);
    groups.Update(placed.World, placed.Results, 1u, farForm.Feature);

    EXPECT_TRUE(RowsDrawing(*m_Services, quadIndex).empty());
    for (const ECS::EntityHandle part : placed.Parts)
        EXPECT_EQ(groups.Overrides().Find(part), nullptr);
}

// Two parts draw one grouped row with two materials: the scene warm is told of both, so neither fade variant is cold.
TEST_F(FarRepresentationGpu, TheSceneWarmIsToldEachMaterialOfAGroupedRow)
{
    NamedFarForm farForm(m_Model, s_Workspace / (GUID::Generate().ToString() + ".gefar"));
    RunFramesWhile([&] { return FarRepresentationTestAccess::DrawOf(farForm.Feature, farForm.Identity) == nullptr; },
                   [&](RenderGraph::RGFrame&) { farForm.Feature.Update(*m_Services); }, kBakeBudget, false);
    ASSERT_NE(FarRepresentationTestAccess::DrawOf(farForm.Feature, farForm.Identity), nullptr);
    FarPlacementWorld placed(m_Model, m_Services->GetMeshGPURegistry().FindHandle({m_Model, 0u}), farForm);
    for (std::size_t part = 0; part < placed.Parts.size(); ++part)
        placed.World.GetComponentForWrite<Components::MeshRenderer>(placed.Parts[part])
            ->materialAssetGuid.Set(GUID::Derive(m_Model, part == 0u ? "warm-test/bark" : "warm-test/leaves"));
    const std::size_t pendingBefore = m_Services->Materials().SceneWarm().PendingCount();
    FarDrawGroups groups(*m_Services);
    groups.Update(placed.World, placed.Results, 1u, farForm.Feature);

    ASSERT_EQ(groups.Overrides().Find(placed.Parts.front())->Mesh, groups.Overrides().Find(placed.Parts.back())->Mesh)
        << "the two parts share one grouped row";
    EXPECT_EQ(m_Services->Materials().SceneWarm().PendingCount(), pendingBefore + 2u);
}

// The record of a check from the fixture's 91 px anchor in which each preset matches up to another size: Default up to
// 64 px, Strict up to 45 px and Loose up to 91 px.
FarMatchRecord LimitedByEachPreset()
{
    FarMatchRecord match;
    const std::pair<float, FarMatchPreset> sizes[] = {{91.0f, FarMatchPreset::Loose},
                                                      {64.0f, FarMatchPreset::Default},
                                                      {45.0f, FarMatchPreset::Strict},
                                                      {32.0f, FarMatchPreset::Strict}};
    for (const auto& [sizePx, preset] : sizes)
    {
        FarMatchSizeRecord size;
        size.SizePx = sizePx;
        size.TolerantOverlap = FarMatchThresholdsOf(preset).TolerantOverlap;
        match.Sizes.push_back(size);
    }
    return match;
}

// A change of preset over a resident far form gives it a quad row with the new match term at once: the old row goes,
// and the far material stays, so nothing is read or uploaded again.
TEST_F(FarRepresentationGpu, AChangeOfThePresetGivesAResidentFarFormANewQuadRowAndNoUpload)
{
    ViewLodPolicy& policy = m_Services->GetViewLodPolicy();
    policy.SetDensityBudget(1.0f);
    policy.SetFarMatchPreset(FarMatchPreset::Default);
    const fs::path file = s_Workspace / (GUID::Generate().ToString() + ".gefar");
    NamedFarForm farForm(m_Model, file, LimitedByEachPreset());
    RunFramesWhile([&] { return FarRepresentationTestAccess::DrawOf(farForm.Feature, farForm.Identity) == nullptr; },
                   [&](RenderGraph::RGFrame&) { farForm.Feature.Update(*m_Services); }, kBakeBudget, false);
    const auto* before = FarRepresentationTestAccess::DrawOf(farForm.Feature, farForm.Identity);
    ASSERT_NE(before, nullptr);
    ASSERT_EQ(before->FarTerms >> 16u, Mathematics::FloatToHalf(32.0f)) << "Default matches up to 64 px";
    const MeshGPUHandle oldQuadRow = before->QuadRow;
    const uint32 oldFarTerms = before->FarTerms;
    const Material* oldMaterial = before->DrawMaterial;
    fs::remove(file);

    policy.SetFarMatchPreset(FarMatchPreset::Strict);
    farForm.Feature.Update(*m_Services);
    policy.SetFarMatchPreset(FarMatchPreset::Default);

    const auto* after = FarRepresentationTestAccess::DrawOf(farForm.Feature, farForm.Identity);
    ASSERT_NE(after, nullptr) << "the far form left residency";
    EXPECT_NE(after->QuadRow, oldQuadRow);
    EXPECT_EQ(m_Services->GetMeshGPURegistry().Find(oldQuadRow), nullptr) << "the old quad row is held";
    EXPECT_EQ(after->FarTerms >> 16u, Mathematics::FloatToHalf(22.5f)) << "Strict matches up to 45 px";
    EXPECT_EQ(after->FarTerms & 0xFFFFu, oldFarTerms & 0xFFFFu) << "the density half follows no preset";
    EXPECT_EQ(after->DrawMaterial, oldMaterial) << "the far form was uploaded again";
    const MeshGPUEntry* quad = m_Services->GetMeshGPURegistry().Find(after->QuadRow);
    ASSERT_NE(quad, nullptr);
    EXPECT_EQ(m_Services->GetGPUScene()->GetMeshes()[quad->gpuMeshIndex].farTerms, after->FarTerms);
}

// A part that extraction prepares again every frame (here, one with morph weights) cannot keep an override: the
// placement draws its own rows and has no far row.
TEST_F(FarRepresentationGpu, APlacementWithAMorphedPartDrawsAsToday)
{
    NamedFarForm farForm(m_Model, s_Workspace / (GUID::Generate().ToString() + ".gefar"));
    RunFramesWhile([&] { return FarRepresentationTestAccess::DrawOf(farForm.Feature, farForm.Identity) == nullptr; },
                   [&](RenderGraph::RGFrame&) { farForm.Feature.Update(*m_Services); }, kBakeBudget, false);
    const auto* draw = FarRepresentationTestAccess::DrawOf(farForm.Feature, farForm.Identity);
    ASSERT_NE(draw, nullptr);
    const uint32 quadIndex = m_Services->GetMeshGPURegistry().Find(draw->QuadRow)->gpuMeshIndex;
    FarPlacementWorld placed(m_Model, m_Services->GetMeshGPURegistry().FindHandle({m_Model, 0u}), farForm);
    placed.World.AddComponentImmediate(placed.Parts.back(), Components::MorphTargetWeights{});
    FarDrawGroups groups(*m_Services);
    groups.Update(placed.World, placed.Results, 1u, farForm.Feature);

    EXPECT_TRUE(RowsDrawing(*m_Services, quadIndex).empty());
    for (const ECS::EntityHandle part : placed.Parts)
        EXPECT_EQ(groups.Overrides().Find(part), nullptr);
}

// A far form that stops drawing takes its far row and its parts' bindings in the same update, and the grouped rows go
// with the last binding, so no part is left on a row whose far form no row draws.
TEST_F(FarRepresentationGpu, AFarFormThatStopsDrawingTakesItsFarRowAndItsPartBindingsInOneUpdate)
{
    NamedFarForm farForm(m_Model, s_Workspace / (GUID::Generate().ToString() + ".gefar"));
    RunFramesWhile([&] { return !farForm.IsResident(); },
                   [&](RenderGraph::RGFrame&) { farForm.Feature.Update(*m_Services); }, kBakeBudget, false);
    ASSERT_NE(FarRepresentationTestAccess::DrawOf(farForm.Feature, farForm.Identity), nullptr);
    const uint32 quadIndex =
        m_Services->GetMeshGPURegistry().Find(FarRepresentationTestAccess::DrawOf(farForm.Feature, farForm.Identity)->QuadRow)->gpuMeshIndex;
    MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    FarPlacementWorld placed(m_Model, meshes.FindHandle({m_Model, 0u}), farForm);
    FarDrawGroups groups(*m_Services);
    groups.Update(placed.World, placed.Results, 1u, farForm.Feature);
    const InstanceRowOverride* binding = groups.Overrides().Find(placed.Parts.front());
    ASSERT_NE(binding, nullptr);
    const MeshGPUHandle groupedRow = binding->Mesh;

    farForm.Feature.SetNamedFarForms(NamedFarForm::kWorld, {});
    farForm.Feature.Update(*m_Services);
    ASSERT_EQ(FarRepresentationTestAccess::DrawOf(farForm.Feature, farForm.Identity), nullptr);
    groups.Update(placed.World, placed.Results, 1u, farForm.Feature);

    EXPECT_TRUE(RowsDrawing(*m_Services, quadIndex).empty()) << "the far row is still drawn";
    for (const ECS::EntityHandle part : placed.Parts)
        EXPECT_EQ(groups.Overrides().Find(part), nullptr) << "a part is still bound";
    EXPECT_EQ(meshes.Find(groupedRow), nullptr) << "the grouped row outlived its last binding";
}

// Until its far form is resident, a placement has no far row and its parts draw their own rows.
TEST_F(FarRepresentationGpu, APlacementWhoseFarFormIsNotResidentDrawsAsToday)
{
    NamedFarForm farForm(m_Model, s_Workspace / (GUID::Generate().ToString() + ".gefar"));
    FarPlacementWorld placed(m_Model, m_Services->GetMeshGPURegistry().FindHandle({m_Model, 0u}), farForm);
    const std::size_t rowsBefore = m_Services->GetGPUScene()->GetInstances().size();
    FarDrawGroups groups(*m_Services);
    groups.Update(placed.World, placed.Results, 1u, farForm.Feature);

    EXPECT_EQ(m_Services->GetGPUScene()->GetInstances().size(), rowsBefore);
    for (const ECS::EntityHandle part : placed.Parts)
        EXPECT_EQ(groups.Overrides().Find(part), nullptr);
}

// A bench tree (the capture bench's model: its bark and leaves) with the far form's sphere fitted as the bake fits it,
// placed with both parts where the model puts them. `leavesOffset` moves the leaves along the root's x.
struct BenchTreePlacement
{
    // With `leavesNode`, the model places the leaves by that node transform, and the leaves' part takes it as its local
    // transform, as the model's entity factory gives it (ModelEntityFactory.cpp).
    BenchTreePlacement(RenderServices& services, const fs::path& file, float leavesOffset,
                       const Mathematics::Matrix4x4& leavesNode = Mathematics::Matrix4x4::Identity())
        : Tree(GUID::Generate())
    {
        std::vector<ForestBench::TreeLevel> levels;
        for (uint32 level = 0; level < ForestBench::kTreeLevelCount; ++level)
            levels.push_back(ForestBench::BuildTreeLevel(kBenchTreeSeed, level));
        Meshes = {BenchTreePartMesh(levels, false), BenchTreePartMesh(levels, true)};
        std::memcpy(Meshes[1].SourceNodeTransform, leavesNode.Data(), sizeof(Meshes[1].SourceNodeTransform));
        const Vector<Mesh>& meshes = Meshes;
        MeshGPURegistry& registry = services.GetMeshGPURegistry();
        for (uint32 submesh = 0; submesh < meshes.size(); ++submesh)
            EXPECT_TRUE(registry.RegisterSubmesh({Tree, submesh}, meshes[submesh]).IsValid());
        FitBenchSphere(meshes, Fitted);
        ModelAsset asset(Tree, "bench_tree.glb");
        asset.SetMeshesForTest(meshes);
        Vector<FarFormPartReach> parts =
            MeasureFarFormPartReach(asset, FarCombination{{GUID::Derive(Tree, "bark"), GUID::Derive(Tree, "leaves")}});
        FarForm = std::make_unique<NamedFarForm>(Tree, file, FarMatchRecord{}, Fitted.SphereCenter, Fitted.SphereRadius,
                                                 std::move(parts));
        Placed = std::make_unique<FarPlacementWorld>(Tree, registry.FindHandle({Tree, 0u}), *FarForm, leavesOffset);
        Placed->World.GetComponentForWrite<Components::MeshRenderer>(Placed->Parts.back())->meshGpuHandleId =
            static_cast<uint64>(registry.FindHandle({Tree, 1u}));
        *Placed->World.GetComponentForWrite<Components::Transform>(Placed->Parts.back()) =
            Components::Transform::FromMatrix4x4(leavesNode);
        Placed->World.ProcessCommands();
        Placed->Hierarchy.Update(Placed->World, 0.0f);
    }

    // Sets the local transform of the bark (`part` 0) or the leaves (1), or of the root, and runs the hierarchy.
    void Place(ECS::EntityHandle entity, const Mathematics::WorldPosition& position, const Mathematics::Quaternion& rotation,
               float scale)
    {
        *Placed->World.GetComponentForWrite<Components::Transform>(entity) =
            Components::Transform::FromTRS(position, rotation, Mathematics::Vector3{scale, scale, scale});
        Placed->World.ProcessCommands();
        Placed->Hierarchy.Update(Placed->World, 0.0f);
    }

    // Forms the far rows once, the far form drawn; true when both parts are bound. `lines` takes the Log.
    bool Bound(RenderServices& services, std::vector<std::string>& lines)
    {
        FarDrawGroups groups(services);
        {
            TestLog::ScopedEngineLogCapture capture(&lines);
            groups.Update(Placed->World, Placed->Results, 1u, FarForm->Feature);
            Logger::Log::Flush();
        }
        return std::all_of(Placed->Parts.begin(), Placed->Parts.end(),
                           [&groups](ECS::EntityHandle part) { return groups.Overrides().Find(part) != nullptr; });
    }

    bool Drawn() const { return FarRepresentationTestAccess::DrawOf(FarForm->Feature, FarForm->Identity) != nullptr; }

    GUID Tree;
    Vector<Mesh> Meshes;
    FarFormLayout Fitted;
    std::unique_ptr<NamedFarForm> FarForm;
    std::unique_ptr<FarPlacementWorld> Placed;
};

// A part that sits where the model puts it lies inside the far form's sphere, which the bake fits to those very
// vertices, so no placement of the bench tree is refused as a moved part.
TEST_F(FarRepresentationGpu, ABenchTreeWherePartsSitAsTheModelPlacesThemIsBound)
{
    BenchTreePlacement bench(*m_Services, s_Workspace / (GUID::Generate().ToString() + ".gefar"), 0.0f);
    RunFramesWhile([&] { return !bench.Drawn(); },
                   [&](RenderGraph::RGFrame&) { bench.FarForm->Feature.Update(*m_Services); }, kBakeBudget, false);
    ASSERT_TRUE(bench.Drawn());
    std::vector<std::string> lines;
    EXPECT_TRUE(bench.Bound(*m_Services, lines)) << "a part inside the far form's sphere is not bound";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "was moved outside the impostor"), 0u);
}

// The stored points are in the mesh's own frame, and the part's matrix holds its node transform: leaves that the model
// places on a turned and moved node, with the sphere fitted through that node as the bake fits it, are bound.
TEST_F(FarRepresentationGpu, ABenchTreeWhoseLeavesSitOnATurnedAndMovedNodeIsBound)
{
    const Mathematics::Matrix4x4 node =
        Mathematics::MakeTranslation(Mathematics::Vector3(0.6f, 0.4f, -0.3f)) * Mathematics::MakeRotationY(0.5f);
    BenchTreePlacement bench(*m_Services, s_Workspace / (GUID::Generate().ToString() + ".gefar"), 0.0f, node);
    RunFramesWhile([&] { return !bench.Drawn(); },
                   [&](RenderGraph::RGFrame&) { bench.FarForm->Feature.Update(*m_Services); }, kBakeBudget, false);
    ASSERT_TRUE(bench.Drawn());
    std::vector<std::string> lines;
    EXPECT_TRUE(bench.Bound(*m_Services, lines)) << "leaves on their node are not bound";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "was moved outside the impostor"), 0u);
}

// The handles of the stored parts resolve at each forming: a mesh that is registered again has a new handle, and its
// part, given that handle, binds at the next forming.
TEST_F(FarRepresentationGpu, AMeshRegisteredAgainBindsAtTheNextForming)
{
    BenchTreePlacement bench(*m_Services, s_Workspace / (GUID::Generate().ToString() + ".gefar"), 0.0f);
    RunFramesWhile([&] { return !bench.Drawn(); },
                   [&](RenderGraph::RGFrame&) { bench.FarForm->Feature.Update(*m_Services); }, kBakeBudget, false);
    ASSERT_TRUE(bench.Drawn());
    FarDrawGroups groups(*m_Services);
    groups.Update(bench.Placed->World, bench.Placed->Results, 1u, bench.FarForm->Feature);
    ASSERT_NE(groups.Overrides().Find(bench.Placed->Parts.back()), nullptr);

    MeshGPURegistry& registry = m_Services->GetMeshGPURegistry();
    const MeshGPUHandle before = registry.FindHandle({bench.Tree, 1u});
    ASSERT_TRUE(registry.UnregisterSubmesh({bench.Tree, 1u}));
    const MeshGPUHandle after = registry.RegisterSubmesh({bench.Tree, 1u}, bench.Meshes[1]);
    ASSERT_TRUE(after.IsValid());
    ASSERT_NE(after, before);
    bench.Placed->World.GetComponentForWrite<Components::MeshRenderer>(bench.Placed->Parts.back())->meshGpuHandleId =
        static_cast<uint64>(after);
    groups.Update(bench.Placed->World, bench.Placed->Results, 2u, bench.FarForm->Feature);

    for (const ECS::EntityHandle part : bench.Placed->Parts)
        EXPECT_NE(groups.Overrides().Find(part), nullptr) << "a part on the mesh registered again is not bound";
}

// The case the check is for: leaves moved 15 m off the tree.
TEST_F(FarRepresentationGpu, ABenchTreeWhoseLeavesWereMovedOutDrawsItsLevels)
{
    BenchTreePlacement bench(*m_Services, s_Workspace / (GUID::Generate().ToString() + ".gefar"), 0.0f);
    RunFramesWhile([&] { return !bench.Drawn(); },
                   [&](RenderGraph::RGFrame&) { bench.FarForm->Feature.Update(*m_Services); }, kBakeBudget, false);
    ASSERT_TRUE(bench.Drawn());
    bench.Place(bench.Placed->Parts.back(), Mathematics::WorldPosition{15.0f, 0.0f, 0.0f}, Mathematics::Quaternion{}, 1.0f);
    std::vector<std::string> lines;
    EXPECT_FALSE(bench.Bound(*m_Services, lines)) << "a part out of the far form's sphere is bound";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "was moved outside the impostor"), 1u);
}

// A part turned about its own origin moves no origin, and its canopy swings out of the sphere.
TEST_F(FarRepresentationGpu, ABenchTreeWhoseLeavesTurnedAboutTheirOwnOriginDrawsItsLevels)
{
    BenchTreePlacement bench(*m_Services, s_Workspace / (GUID::Generate().ToString() + ".gefar"), 0.0f);
    RunFramesWhile([&] { return !bench.Drawn(); },
                   [&](RenderGraph::RGFrame&) { bench.FarForm->Feature.Update(*m_Services); }, kBakeBudget, false);
    ASSERT_TRUE(bench.Drawn());
    bench.Place(bench.Placed->Parts.back(), Mathematics::WorldPosition{0.0f, 0.0f, 0.0f},
                Mathematics::Quaternion::FromAxisAngle(Mathematics::Vector3(1.0f, 0.0f, 0.0f), std::numbers::pi_v<float> / 2.0f), 1.0f);
    std::vector<std::string> lines;
    EXPECT_FALSE(bench.Bound(*m_Services, lines)) << "a part out of the far form's sphere is bound";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "was moved outside the impostor"), 1u);
}

// A part scaled by 1.5 about its own origin reaches out of the sphere.
TEST_F(FarRepresentationGpu, ABenchTreeWhoseLeavesWereScaledUpDrawsItsLevels)
{
    BenchTreePlacement bench(*m_Services, s_Workspace / (GUID::Generate().ToString() + ".gefar"), 0.0f);
    RunFramesWhile([&] { return !bench.Drawn(); },
                   [&](RenderGraph::RGFrame&) { bench.FarForm->Feature.Update(*m_Services); }, kBakeBudget, false);
    ASSERT_TRUE(bench.Drawn());
    bench.Place(bench.Placed->Parts.back(), Mathematics::WorldPosition{0.0f, 0.0f, 0.0f}, Mathematics::Quaternion{}, 1.5f);
    std::vector<std::string> lines;
    EXPECT_FALSE(bench.Bound(*m_Services, lines)) << "a part out of the far form's sphere is bound";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "was moved outside the impostor"), 1u);
}

// A part moved a little that stays inside the sphere stays bound: the bark reaches 7.9 m of the 9.27 m sphere.
TEST_F(FarRepresentationGpu, ABenchTreeWhoseBarkMovedOneMetreStaysBound)
{
    BenchTreePlacement bench(*m_Services, s_Workspace / (GUID::Generate().ToString() + ".gefar"), 0.0f);
    RunFramesWhile([&] { return !bench.Drawn(); },
                   [&](RenderGraph::RGFrame&) { bench.FarForm->Feature.Update(*m_Services); }, kBakeBudget, false);
    ASSERT_TRUE(bench.Drawn());
    bench.Place(bench.Placed->Parts.front(), Mathematics::WorldPosition{1.0f, 0.0f, 0.0f}, Mathematics::Quaternion{}, 1.0f);
    std::vector<std::string> lines;
    EXPECT_TRUE(bench.Bound(*m_Services, lines)) << "a part inside the far form's sphere is not bound";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "was moved outside the impostor"), 0u);
}

// The root's scale scales the far form's sphere and every part with it.
TEST_F(FarRepresentationGpu, ABenchTreeWithARootScaledBy1Point3IsBound)
{
    BenchTreePlacement bench(*m_Services, s_Workspace / (GUID::Generate().ToString() + ".gefar"), 0.0f);
    RunFramesWhile([&] { return !bench.Drawn(); },
                   [&](RenderGraph::RGFrame&) { bench.FarForm->Feature.Update(*m_Services); }, kBakeBudget, false);
    ASSERT_TRUE(bench.Drawn());
    bench.Place(bench.Placed->Root, Mathematics::WorldPosition{10.0f, 0.0f, 5.0f}, Mathematics::Quaternion{}, 1.3f);
    std::vector<std::string> lines;
    EXPECT_TRUE(bench.Bound(*m_Services, lines)) << "a part inside the far form's sphere is not bound";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "was moved outside the impostor"), 0u);
}

// The root stands half a metre before the sector boundary at 512 m, and the bark moved 1 m crosses it.
TEST_F(FarRepresentationGpu, ABenchTreeWithABarkInAnotherSectorThanItsRootIsBound)
{
    BenchTreePlacement bench(*m_Services, s_Workspace / (GUID::Generate().ToString() + ".gefar"), 0.0f);
    RunFramesWhile([&] { return !bench.Drawn(); },
                   [&](RenderGraph::RGFrame&) { bench.FarForm->Feature.Update(*m_Services); }, kBakeBudget, false);
    ASSERT_TRUE(bench.Drawn());
    bench.Place(bench.Placed->Root, Mathematics::WorldPosition{511.5f, 0.0f, 5.0f}, Mathematics::Quaternion{}, 1.0f);
    bench.Place(bench.Placed->Parts.front(), Mathematics::WorldPosition{1.0f, 0.0f, 0.0f}, Mathematics::Quaternion{}, 1.0f);
    std::vector<std::string> lines;
    EXPECT_TRUE(bench.Bound(*m_Services, lines)) << "a part inside the far form's sphere is not bound";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "was moved outside the impostor"), 0u);
}

// A part moved out of the far form's sphere is not what the far form shows: the whole placement draws its own rows,
// and the Log says why once, as an Info line that names the placement's entity, its position and the part.
TEST_F(FarRepresentationGpu, APlacementWithAPartOutsideTheFarFormsSphereDrawsAsToday)
{
    NamedFarForm farForm(m_Model, s_Workspace / (GUID::Generate().ToString() + ".gefar"));
    RunFramesWhile([&] { return !farForm.IsResident(); },
                   [&](RenderGraph::RGFrame&) { farForm.Feature.Update(*m_Services); }, kBakeBudget, false);
    const uint32 quadIndex =
        m_Services->GetMeshGPURegistry().Find(FarRepresentationTestAccess::DrawOf(farForm.Feature, farForm.Identity)->QuadRow)->gpuMeshIndex;
    FarPlacementWorld placed(m_Model, m_Services->GetMeshGPURegistry().FindHandle({m_Model, 0u}), farForm, 10.0f);
    FarDrawGroups groups(*m_Services);
    std::vector<Logger::LogMessage> messages;
    {
        TestLog::ScopedEngineLogCapture capture(&messages);
        groups.Update(placed.World, placed.Results, 1u, farForm.Feature);
        groups.Update(placed.World, placed.Results, 2u, farForm.Feature);
        Logger::Log::Flush();
    }

    EXPECT_TRUE(RowsDrawing(*m_Services, quadIndex).empty());
    for (const ECS::EntityHandle part : placed.Parts)
        EXPECT_EQ(groups.Overrides().Find(part), nullptr);
    const std::string expected =
        std::format("Impostors: \"Tree 7\" (entity {}, at 10.0, 0.0, 5.0) draws its LODs at every distance, because "
                    "its part (entity {}) was moved outside the impostor of its model.",
                    placed.Root.ToString(), placed.Parts.back().ToString());
    EXPECT_EQ(std::count_if(messages.begin(), messages.end(), [&expected](const Logger::LogMessage& message)
                            { return message.Level == Logger::LogLevel::Info &&
                                     message.Message.find(expected) != std::string::npos; }),
              1);
    EXPECT_EQ(std::count_if(messages.begin(), messages.end(), [](const Logger::LogMessage& message)
                            { return message.Message.find("Impostors:") != std::string::npos; }),
              1);
}

// One edit moves a part of each of two placements of one far form out of its sphere. The Log writes one Info line
// for the impostor: it names the first placement and counts the other one. A forming with no change writes no line.
TEST_F(FarRepresentationGpu, OneEditThatMovesPartsOfTwoPlacementsLogsOneLineForTheImpostor)
{
    NamedFarForm farForm(m_Model, s_Workspace / (GUID::Generate().ToString() + ".gefar"));
    RunFramesWhile([&] { return !farForm.IsResident(); },
                   [&](RenderGraph::RGFrame&) { farForm.Feature.Update(*m_Services); }, kBakeBudget, false);
    const MeshGPUHandle mesh = m_Services->GetMeshGPURegistry().FindHandle({m_Model, 0u});
    FarPlacementWorld placed(m_Model, mesh, farForm);
    placed.AddPlacement(m_Model, mesh, farForm, "Tree 8", FarPlacementWorld::RootAt(30.0f), 0.0f);
    FarDrawGroups groups(*m_Services);
    groups.Update(placed.World, placed.Results, 1u, farForm.Feature);
    ASSERT_NE(groups.Overrides().Find(placed.Parts.back()), nullptr) << "the first placement is not bound before the edit";

    std::vector<Logger::LogMessage> messages;
    std::size_t afterEdit = 0;
    {
        TestLog::ScopedEngineLogCapture capture(&messages);
        for (const auto& [root, result] : placed.Results)
            placed.MovePart(result.Parts.back(), 10.0f);
        placed.FinishEdit();
        groups.Update(placed.World, placed.Results, 2u, farForm.Feature);
        Logger::Log::Flush();
        afterEdit = messages.size();
        groups.Update(placed.World, placed.Results, 3u, farForm.Feature);
        Logger::Log::Flush();
    }

    const std::string expected =
        std::format("Impostors: \"Tree 7\" (entity {}, at 10.0, 0.0, 5.0) and 1 more placement of its model draw "
                    "their LODs at every distance, because a part was moved outside the impostor of the model.",
                    placed.Root.ToString());
    const auto impostorLines = [&messages](std::size_t count)
    {
        return std::count_if(messages.begin(), messages.begin() + static_cast<std::ptrdiff_t>(count),
                             [](const Logger::LogMessage& message)
                             { return message.Message.find("Impostors:") != std::string::npos; });
    };
    EXPECT_EQ(impostorLines(afterEdit), 1) << "one edit wrote another count of lines for the impostor";
    EXPECT_EQ(std::count_if(messages.begin(), messages.end(), [&expected](const Logger::LogMessage& message)
                            { return message.Level == Logger::LogLevel::Info &&
                                     message.Message.find(expected) != std::string::npos; }),
              1);
    EXPECT_EQ(impostorLines(messages.size()), impostorLines(afterEdit)) << "a forming with no change wrote a line";
}

namespace
{

// The half side of the window read inside the far quad, which spans about 23 pixels.
constexpr uint32 kHalfCoverageWindowHalf = 5u;
// The threshold at the 8 phases of TAA (the noise shifted by the golden ratio's fraction per phase) keeps each pixel of
// coverage 128/255 in 3 to 5 phases, and a share of 0.502 of the pixels over the phases.
constexpr uint32 kFewestPhasesKept = 3u;
constexpr uint32 kMostPhasesKept = 5u;
constexpr double kHalfCoverageShare = 128.0 / 255.0;
constexpr double kKeptShareTolerance = 0.05;
// Frames drawn after the far form and its quad first show, so their variants are built before the kept frames.
constexpr uint32 kPhaseSettleFrames = 4u;
// The kept frames of the cascade run: each compares its cascades with the frame before.
constexpr uint32 kCascadeKeptFrames = 4u;

// One frame per phase of the TAA jitter sequence, of a far form whose frames cover half of each pixel.
FarFrameSetup HalfCoverageSetup(bool taa)
{
    FarFrameSetup setup;
    setup.Coverage = kHalfCoverage;
    setup.Taa = taa;
    setup.SettleFrames = kPhaseSettleFrames;
    setup.KeptFrames = kFarFrameJitterPhases;
    return setup;
}

// For each pixel of the window about `pixel`, row by row: the kept frames in which the pixel holds depth.
Vector<uint32> KeptFrameCounts(const FarFrames& frames, std::pair<uint32, uint32> pixel)
{
    Vector<uint32> counts;
    for (uint32 y = pixel.second - kHalfCoverageWindowHalf; y <= pixel.second + kHalfCoverageWindowHalf; ++y)
        for (uint32 x = pixel.first - kHalfCoverageWindowHalf; x <= pixel.first + kHalfCoverageWindowHalf; ++x)
        {
            uint32 kept = 0;
            for (const Vector<float>& depth : frames.Depths)
                kept += depth[static_cast<std::size_t>(y) * kLitQuadViewSide + x] > 0.0f ? 1u : 0u;
            counts.push_back(kept);
        }
    return counts;
}

// A pixel whose noise lies this close to the coverage can round either way on the device (the CPU twin agrees to within
// float rounding).
constexpr float kNoiseRoundingMargin = 1e-4f;

// What the threshold at phase 0 does with a pixel. Undecided: the threshold lies within kNoiseRoundingMargin of the
// coverage, or its sum before the wrap lies within it of 1.
enum class PhaseZeroPixel : uint8
{
    Kept,
    Dropped,
    Undecided
};

// The threshold at phase 0 of the far tree at `place` for each pixel of the window about `pixel`, row by row, at
// coverage `coverage`.
Vector<PhaseZeroPixel> PhaseZeroPixels(std::pair<uint32, uint32> pixel, float coverage, const Mathematics::Vector3& place)
{
    const uint32 key = FarTreeKeyAt(place);
    Vector<PhaseZeroPixel> pixels;
    for (uint32 y = pixel.second - kHalfCoverageWindowHalf; y <= pixel.second + kHalfCoverageWindowHalf; ++y)
        for (uint32 x = pixel.first - kHalfCoverageWindowHalf; x <= pixel.first + kHalfCoverageWindowHalf; ++x)
        {
            const float sum = FarTreeThresholdSum(x, y, key);
            const float threshold = Math::Fract(sum);
            if (std::abs(threshold - coverage) < kNoiseRoundingMargin || std::abs(sum - 1.0f) < kNoiseRoundingMargin)
                pixels.push_back(PhaseZeroPixel::Undecided);
            else
                pixels.push_back(coverage > threshold ? PhaseZeroPixel::Kept : PhaseZeroPixel::Dropped);
        }
    return pixels;
}

// The far form's quad as a shadow caster under TAA, its cascades drawn again on every frame.
FarFrameSetup CascadeQuadSetup(uint8 coverage, uint32 keptFrames)
{
    FarFrameSetup setup;
    setup.Coverage = coverage;
    setup.FarQuadCasterOffsets = {Mathematics::Vector3()};
    setup.ReadsCascades = true;
    setup.SettleFrames = kPhaseSettleFrames;
    setup.KeptFrames = keptFrames;
    return setup;
}

// The transmission share of map 3 (R) at the center of frame (0, 0), which shows the card's front
// (TheBakeShowsTheCardFromTheFrameThatFacesIt). -1 when the form has no map 3 or the map does not decode.
int TransmissionAtFrontCenter(const FarFormFile& file)
{
    const uint32 side = file.Layout.FrameCount * file.Layout.FrameSize;
    std::vector<uint8> rgba;
    if (file.Maps.Map3.empty() || !DecodeBlockPayloadRGBA8(::GameEngine::TextureFormat::BC4, side, side,
                                                           file.Maps.Map3[0].data(), file.Maps.Map3[0].size(), rgba))
        return -1;
    const uint32 center = file.Layout.FrameSize / 2u;
    return rgba[(center * side + center) * 4u];
}

} // namespace

// Under TAA a far pixel of half coverage is kept in about half of the jitter phases. Without TAA each pixel is kept
// in every frame or in none, as the far tree's own threshold at phase 0 decides it.
TEST_F(FarRepresentationGpu, UnderTemporalAntiAliasingAHalfCoveredFarPixelIsKeptInAboutHalfThePhases)
{
    const FarFrames taa = RenderFarFrames(HalfCoverageSetup(true));
    const FarFrames still = RenderFarFrames(HalfCoverageSetup(false));
    ASSERT_TRUE(taa.Rendered) << "the half-covered quad did not draw under TAA within the frame limit";
    ASSERT_TRUE(still.Rendered) << "the half-covered quad did not draw without TAA within the frame limit";
    ASSERT_EQ(taa.Depths.size(), kFarFrameJitterPhases);
    ASSERT_EQ(still.Depths.size(), kFarFrameJitterPhases);

    const Vector<uint32> taaCounts = KeptFrameCounts(taa, taa.QuadPixel);
    const auto [fewest, most] = std::minmax_element(taaCounts.begin(), taaCounts.end());
    const uint32 outside = static_cast<uint32>(std::count_if(
        taaCounts.begin(), taaCounts.end(),
        [](uint32 kept) { return kept < kFewestPhasesKept || kept > kMostPhasesKept; }));
    uint32 keptTotal = 0;
    for (const uint32 kept : taaCounts)
        keptTotal += kept;
    const double share = static_cast<double>(keptTotal) / (taaCounts.size() * kFarFrameJitterPhases);
    RecordProperty("TaaPhasesKept", std::format("{}..{}", *fewest, *most));
    RecordProperty("TaaKeptShare", std::format("{:.4f}", share));
    EXPECT_EQ(outside, 0u) << "pixels kept in fewer than " << kFewestPhasesKept << " or more than " << kMostPhasesKept
                           << " of " << kFarFrameJitterPhases << " phases; the kept counts run " << *fewest << " to "
                           << *most;
    EXPECT_NEAR(share, kHalfCoverageShare, kKeptShareTolerance);

    const Vector<uint32> stillCounts = KeptFrameCounts(still, still.QuadPixel);
    const uint32 changing = static_cast<uint32>(std::count_if(stillCounts.begin(), stillCounts.end(),
                                                               [](uint32 kept)
                                                               { return kept != 0u && kept != kFarFrameJitterPhases; }));
    Vector<uint8> keptMask;
    for (const uint32 kept : stillCounts)
        keptMask.push_back(kept == kFarFrameJitterPhases ? 1u : 0u);
    RecordProperty("NoTaaKeptMaskHash", std::format("{:016x}", Hashing::Fnv1a64(keptMask.data(), keptMask.size())));
    EXPECT_EQ(changing, 0u) << "without TAA a far pixel is kept in some frames and not in others";

    const Vector<PhaseZeroPixel> expected =
        PhaseZeroPixels(still.QuadPixel, static_cast<float>(kHalfCoverage) / static_cast<float>(kFullCoverage),
                        LitQuadSphereCenter());
    uint32 undecided = 0;
    uint32 mismatched = 0;
    for (std::size_t index = 0; index < expected.size(); ++index)
    {
        if (expected[index] == PhaseZeroPixel::Undecided)
            ++undecided;
        else if ((expected[index] == PhaseZeroPixel::Kept) != (keptMask[index] == 1u))
            ++mismatched;
    }
    RecordProperty("NoTaaUndecidedPixels", std::to_string(undecided));
    RecordProperty("NoTaaPixelsUnlikePhaseZero", std::to_string(mismatched));
    EXPECT_EQ(mismatched, 0u) << "without TAA the far form keeps other pixels than the threshold at phase 0";
}

// Under TAA a shadow view reads the coverage threshold at phase 0, so every redraw of a cascade writes the same texels
// of the far form. The witness: the far quad writes fewer cascade texels at half coverage than at full coverage.
TEST_F(FarRepresentationGpu, ACascadeDrawsTheSameTexelsOfAFarFormOnEveryFrameUnderTemporalAntiAliasing)
{
    const FarFrames half = RenderFarFrames(CascadeQuadSetup(kHalfCoverage, kCascadeKeptFrames));
    const FarFrames full = RenderFarFrames(CascadeQuadSetup(kFullCoverage, 1u));
    ASSERT_TRUE(half.Rendered) << "the half-covered quad did not draw within the frame limit";
    ASSERT_TRUE(full.Rendered) << "the fully covered quad did not draw within the frame limit";
    ASSERT_EQ(half.CascadeTexelsWritten.size(), kCascadeKeptFrames);
    ASSERT_EQ(half.CascadeTexelsChanged.size(), kCascadeKeptFrames - 1u);
    ASSERT_EQ(full.CascadeTexelsWritten.size(), 1u);

    uint64 changed = 0;
    for (const uint64 texels : half.CascadeTexelsChanged)
        changed += texels;
    RecordProperty("CascadeTexelsWrittenHalf", std::to_string(half.CascadeTexelsWritten.front()));
    RecordProperty("CascadeTexelsWrittenFull", std::to_string(full.CascadeTexelsWritten.front()));
    RecordProperty("CascadeTexelsChanged", std::to_string(changed));
    EXPECT_LT(half.CascadeTexelsWritten.front(), full.CascadeTexelsWritten.front())
        << "the cascades do not draw the far form's coverage test";
    EXPECT_EQ(changed, 0u) << "the cascades draw other texels of the far form from one frame to the next";
}

// A leaf card with subsurface transmission: the capture writes the material's transmission share, and map 3 stores it
// in R within three steps of 8 bits (the target, the mean of the samples, the BC4 encode).
TEST_F(FarRepresentationGpu, TheBakeStoresTheTransmissionShareOfATransmissiveLeaf)
{
    constexpr float kThickness = 0.6f;
    constexpr int kShareTolerance = 3;
    MaterialDocument document = CardDocument(1.0f);
    document.properties["enableSubsurface"] = true;
    document.properties["thickness"] = kThickness;
    const GUID material = RegisterMaterial(document);
    FarRepresentationBaker baker(*m_Services, nullptr);
    const FarBakeRequest request = MakeRequest(material, s_Workspace / "transmissive-leaf.gefar");
    baker.Request(request);
    RunFrames(baker, material);
    ASSERT_EQ(baker.GetState(m_Model, request.Combination), FarBakeState::Baked)
        << baker.GetFailure(m_Model, request.Combination);

    FarFormFile file;
    ASSERT_EQ(ReadFarFormFile(request.Output, m_Model, request.Combination, &request.Key, file), FarFormStatus::Hit);
    const int share = TransmissionAtFrontCenter(file);
    RecordProperty("TransmissionByte", share);
    EXPECT_NEAR(share, std::lround(kThickness * 255.0f), kShareTolerance) << "the bake lost the transmission share";
}

// A leaf card with no transmission bakes no map 3, so a far tree of such leaves gets no light through its crown and
// pays no fetch and no memory for it.
TEST_F(FarRepresentationGpu, ALeafWithNoTransmissionBakesNoMapThree)
{
    const GUID material = RegisterCardMaterial(1.0f);
    FarRepresentationBaker baker(*m_Services, nullptr);
    const FarBakeRequest request = MakeRequest(material, s_Workspace / "opaque-leaf.gefar");
    baker.Request(request);
    RunFrames(baker, material);
    ASSERT_EQ(baker.GetState(m_Model, request.Combination), FarBakeState::Baked)
        << baker.GetFailure(m_Model, request.Combination);

    FarFormFile file;
    ASSERT_EQ(ReadFarFormFile(request.Output, m_Model, request.Combination, &request.Key, file), FarFormStatus::Hit);
    EXPECT_TRUE(file.Maps.Map3.empty()) << "a leaf with no transmission baked map 3";
}

// A part whose material's shader did not compile can never draw: the match check ends as failed, and its failure names
// the material and the shader, before its budget ends.
TEST_F(FarRepresentationGpu, AMatchCheckWhosePartDidNotCompileFailsAndNamesTheMaterialAndTheShader)
{
    const GUID material = RegisterCardMaterial(1.0f);
    FarBakeRequest request = MakeRequest(material, s_Workspace / "check-broken-part.gefar");
    // A switch size whose ladder holds sizes, so the check has passes to draw.
    request.SwitchSizePx = 40.0f;
    ASSERT_FALSE(FarMatchLadder(request.SwitchSizePx, kFarMatchLadder).empty());
    FarRepresentationBaker baker(*m_Services, nullptr);
    BakeToTheEnd(baker, request);
    FarFormFile file;
    ASSERT_EQ(ReadFarFormFile(request.Output, m_Model, request.Combination, &request.Key, file), FarFormStatus::Hit);

    std::ofstream(s_Workspace / "Assets" / "far_check_broken_surface.glsl")
        << "void EvaluateSurface(SurfaceInput si, inout SurfaceOutput so) { this does not compile; }\n";
    MaterialDocument broken = CardDocument(1.0f);
    broken.materialName = "FarCheckBrokenPart";
    broken.surfaceShader = "far_check_broken_surface.glsl";
    const GUID brokenMaterial = GUID::Generate();
    ASSERT_NE(m_Services->Materials().RegisterMaterialFromDocument(brokenMaterial, broken), nullptr);
    ASSERT_FALSE(m_Services->Materials().Registry().Find(brokenMaterial)->GetGraphicsPipelineId().IsValid());
    request.Parts[0].Material = brokenMaterial;

    const GUID card = GUID::Generate();
    ASSERT_TRUE(m_Services->GetMeshGPURegistry().RegisterSubmesh({card, 0u}, MakeCardMesh()).IsValid());
    const CameraId cameraId = m_Services->Views().AllocateCamera("FarCheckBrokenPart.Camera");
    const ViewId viewId = m_Services->Views().AllocateView("FarCheckBrokenPart.View", cameraId,
                                                           ViewPurpose::UtilityCapture, ViewParticipation::OnDemand);
    FarMatchRun run(request, Vector<uint32>(request.Parts.size(), 0u), card, file.Maps);
    FarMatchRun::Step step = FarMatchRun::Step::Running;
    std::string failure;
    RunFramesWhile([&step] { return step == FarMatchRun::Step::Running; },
                   [&](RenderGraph::RGFrame& frame)
                   { step = run.Advance(frame, *m_Services, viewId, cameraId, failure); },
                   std::chrono::seconds(60));
    EXPECT_EQ(step, FarMatchRun::Step::Failed) << "the check still waits for a part that cannot draw";
    EXPECT_NE(failure.find("FarCheckBrokenPart"), std::string::npos) << failure;
    EXPECT_NE(failure.find("far_check_broken_surface.glsl"), std::string::npos) << failure;
    m_Services->GetMeshGPURegistry().UnregisterSubmesh({card, 0u});
}

namespace
{

// The name that the parts of the match-check tests share with another material.
constexpr const char* kSharedPartName = "FarCheckSharedName";
// The steps that a check takes on a part with no program and no compile in flight.
constexpr uint32 kStepsWithoutProgram = 8u;

// True when submesh 0 of `model` is resident and drawable.
bool SubmeshLanded(MeshGPURegistry& meshes, const GUID& model)
{
    const MeshGPUHandle handle = meshes.FindHandle({model, 0u});
    const MeshGPUEntry* entry = handle.IsValid() ? meshes.Find(handle) : nullptr;
    MeshGPUEntryBindings bindings{};
    return entry && meshes.IsFlushResident(*entry) && meshes.TryGetDrawableBindings(*entry, bindings);
}

// A material of `name` whose surface `surfaceFile`, in the project's assets, does not compile; registered inline, so it
// has no program and leaves its failure in the log.
MaterialDocument FailingPartDocument(const char* name, const std::string& surfaceFile, const fs::path& workspace)
{
    std::ofstream(workspace / "Assets" / surfaceFile)
        << "void EvaluateSurface(SurfaceInput si, inout SurfaceOutput so) { this does not compile; }\n";
    MaterialDocument document = CardDocument(1.0f);
    document.materialName = name;
    document.surfaceShader = surfaceFile;
    return document;
}

// A far match check stepped by hand through one view.
struct MatchCheckSteps
{
    FarMatchRun& Run;
    RenderServices& Services;
    ViewId View;
    CameraId Camera;
    FarMatchRun::Step Step = FarMatchRun::Step::Running;
    std::string Failure;
    uint32 Steps = 0;

    void Advance(RenderGraph::RGFrame& frame)
    {
        Step = Run.Advance(frame, Services, View, Camera, Failure);
        ++Steps;
    }
};

// Steps `steps` while `part`'s base compile is in flight. The compile's state is read in each frame after the frame's
// publishes, just before the step that it judges.
struct StepsWhileCompiling
{
    MatchCheckSteps& Steps;
    GUID Part;
    bool PartCompiles = true;

    bool Continues() const { return PartCompiles && Steps.Step == FarMatchRun::Step::Running; }
    void Advance(RenderGraph::RGFrame& frame)
    {
        PartCompiles = Steps.Services.Materials().IsBaseCompileInFlight(Part);
        if (PartCompiles)
            Steps.Advance(frame);
    }
};

} // namespace

// The far form of the card material for a match check, baked with a ladder of sizes, and a card mesh landed for the
// check's candidate.
void FarRepresentationGpu::PrepareMatchCheck(FarBakeRequest& request, FarFormFile& file, GUID& card)
{
    request = MakeRequest(RegisterCardMaterial(1.0f), s_Workspace / (GUID::Generate().ToString() + ".gefar"));
    request.SwitchSizePx = 40.0f;
    ASSERT_FALSE(FarMatchLadder(request.SwitchSizePx, kFarMatchLadder).empty());
    FarRepresentationBaker baker(*m_Services, nullptr);
    BakeToTheEnd(baker, request);
    ASSERT_EQ(ReadFarFormFile(request.Output, m_Model, request.Combination, &request.Key, file), FarFormStatus::Hit);
    card = GUID::Generate();
    MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    ASSERT_TRUE(meshes.RegisterSubmesh({card, 0u}, MakeCardMesh()).IsValid());
    RunFramesWhile([&meshes, &card] { return !SubmeshLanded(meshes, card); }, [](RenderGraph::RGFrame&) {}, kBakeBudget);
    ASSERT_TRUE(SubmeshLanded(meshes, card)) << "the card did not land";
}

// A part whose material still compiles on a worker can still draw: the check keeps running while it compiles, when the
// shader error log holds the failure of another material of the same name, and when it holds a failure of the part's
// own name, surface shader and material file from an earlier compile.
TEST_F(FarRepresentationGpu, AMatchCheckWaitsForAPartThatStillCompilesWhenAnotherMaterialOfItsNameFailed)
{
    FarBakeRequest request;
    FarFormFile file;
    GUID card;
    PrepareMatchCheck(request, file, card);
    if (HasFatalFailure())
        return;
    MaterialSystem& materials = m_Services->Materials();
    ASSERT_NE(materials.RegisterMaterialFromDocument(
                  GUID::Generate(), FailingPartDocument(kSharedPartName, "far_check_failed_surface.glsl", s_Workspace)),
              nullptr);
    ASSERT_GT(materials.ShaderErrors().Count(), 0u) << "the failed material left no entry in the log";

    // The part: a material of the same name with the standard surface, its base compile on a worker. It is opaque,
    // unlike the card's material, so no program of this test serves it from the cache.
    MaterialDocument compiling = CardDocument(1.0f);
    compiling.materialName = kSharedPartName;
    compiling.alphaMode = MaterialAlphaMode::Opaque;
    const GUID compilingMaterial = GUID::Generate();
    ASSERT_NE(materials.RegisterMaterialFromDocument(compilingMaterial, compiling, MaterialKeyword::None,
                                                     MaterialSystem::BaseCompileMode::Async),
              nullptr);
    ASSERT_TRUE(materials.IsBaseCompileInFlight(compilingMaterial))
        << "the part compiled inline: the test needs a compile in flight";
    const Material* part = materials.Registry().Find(compilingMaterial);
    ASSERT_NE(part, nullptr);
    ShaderCompileErrorLog::Entry earlier;
    earlier.MaterialName = kSharedPartName;
    earlier.SurfaceShaderPath = part->GetCompileSpec().surfaceShaderPath;
    earlier.MaterialAssetPath = part->GetMaterialAssetPath();
    earlier.Errors = {"a failure of an earlier compile of the part"};
    materials.ShaderErrors().ReportFailure(earlier);
    request.Parts[0].Material = compilingMaterial;

    const CameraId cameraId = m_Services->Views().AllocateCamera("FarCheckCompilingPart.Camera");
    const ViewId viewId = m_Services->Views().AllocateView("FarCheckCompilingPart.View", cameraId,
                                                           ViewPurpose::UtilityCapture, ViewParticipation::OnDemand);
    FarMatchRun run(request, Vector<uint32>(request.Parts.size(), 0u), card, file.Maps);
    MatchCheckSteps steps{run, *m_Services, viewId, cameraId};
    StepsWhileCompiling whileCompiling{steps, compilingMaterial};
    RunFramesWhile([&whileCompiling] { return whileCompiling.Continues(); },
                   [&whileCompiling](RenderGraph::RGFrame& frame) { whileCompiling.Advance(frame); }, kBakeBudget);
    RecordProperty("StepsWhileCompiling", static_cast<int>(steps.Steps));
    ASSERT_GT(steps.Steps, 0u) << "the part compiled before the check took a step";
    EXPECT_EQ(steps.Step, FarMatchRun::Step::Running) << "the check ended while its part still compiled: " << steps.Failure;
    m_Services->GetMeshGPURegistry().UnregisterSubmesh({card, 0u});
}

// A part with no program and no compile in flight fails the check only for a failure of that material: with only
// another material's failure of its name in the log, the check keeps running.
TEST_F(FarRepresentationGpu, AMatchCheckKeepsRunningForAPartWhenOnlyAnotherMaterialOfItsNameFailed)
{
    FarBakeRequest request;
    FarFormFile file;
    GUID card;
    PrepareMatchCheck(request, file, card);
    if (HasFatalFailure())
        return;
    MaterialSystem& materials = m_Services->Materials();
    // The part: no program, no compile in flight, and its own entry cleared from the log.
    const GUID partMaterial = GUID::Generate();
    ASSERT_NE(materials.RegisterMaterialFromDocument(
                  partMaterial, FailingPartDocument(kSharedPartName, "far_check_part_surface.glsl", s_Workspace)),
              nullptr);
    ASSERT_FALSE(materials.Registry().Find(partMaterial)->GetGraphicsPipelineId().IsValid());
    ASSERT_FALSE(materials.IsBaseCompileInFlight(partMaterial));
    materials.ShaderErrors().Clear();
    // The only entry: another material of the part's name, with another surface shader.
    ASSERT_NE(materials.RegisterMaterialFromDocument(
                  GUID::Generate(), FailingPartDocument(kSharedPartName, "far_check_other_surface.glsl", s_Workspace)),
              nullptr);
    ASSERT_EQ(materials.ShaderErrors().Count(), 1u) << "the log holds other entries than the other material's";
    request.Parts[0].Material = partMaterial;

    const CameraId cameraId = m_Services->Views().AllocateCamera("FarCheckNoProgramPart.Camera");
    const ViewId viewId = m_Services->Views().AllocateView("FarCheckNoProgramPart.View", cameraId,
                                                           ViewPurpose::UtilityCapture, ViewParticipation::OnDemand);
    FarMatchRun run(request, Vector<uint32>(request.Parts.size(), 0u), card, file.Maps);
    MatchCheckSteps steps{run, *m_Services, viewId, cameraId};
    RunFramesWhile([&steps] { return steps.Step == FarMatchRun::Step::Running && steps.Steps < kStepsWithoutProgram; },
                   [&steps](RenderGraph::RGFrame& frame) { steps.Advance(frame); }, kBakeBudget);
    EXPECT_EQ(steps.Steps, kStepsWithoutProgram) << "the check stopped stepping: " << steps.Failure;
    EXPECT_EQ(steps.Step, FarMatchRun::Step::Running)
        << "the check failed its part for another material's failure: " << steps.Failure;
    m_Services->GetMeshGPURegistry().UnregisterSubmesh({card, 0u});
}

// The composed forward shader filters the sun's light by the water above the surface that it lights: a sphere 20 m under
// a sea keeps, in each channel, the share of the light that is left after the refracted way down. With its pixel in a
// box of air that reaches over the surface it keeps all of it.
TEST_F(FarRepresentationGpu, ASurfaceUnderTheSeaKeepsTheShareOfTheSunThatTheWaterLeaves)
{
    constexpr float kDepth = 20.0f;
    constexpr float kAirOverWater = 1.0f / 1.333f;
    FarFrameSetup setup;
    setup.Taa = false;
    setup.SunCastsShadows = false;
    setup.SunDirection = Mathematics::Vector3(0.2f, -0.6f, 0.77f).Normalize();
    setup.CasterCenter = LitQuadSphereCenter() + Mathematics::Vector3(6.0f, 0.0f, -2.0f);
    const FarFrames dry = RenderFarFrames(setup);

    WaterLight sea{};
    sea.AttenuationPerMeter = Mathematics::Vector3(0.06f, 0.03f, 0.01f);
    sea.SurfaceY = setup.CasterCenter->y + kDepth;
    setup.Water = sea;
    const FarFrames wet = RenderFarFrames(setup);
    const Mathematics::Vector3 reach(4.0f, 2.0f * kDepth, 4.0f);
    sea.DryBoxes[2] = {*setup.CasterCenter - reach, *setup.CasterCenter + reach};
    setup.Water = sea;
    const FarFrames inAir = RenderFarFrames(setup);
    ASSERT_TRUE(dry.Rendered && wet.Rendered && inAir.Rendered) << "the sphere did not draw within the frame limit";

    const Mathematics::Vector4 lit = dry.ColorAt(0u, dry.CasterPixel);
    const Mathematics::Vector4 filtered = wet.ColorAt(0u, wet.CasterPixel);
    const Mathematics::Vector4 aired = inAir.ColorAt(0u, inAir.CasterPixel);
    const float sine = std::sqrt(1.0f - setup.SunDirection.y * setup.SunDirection.y) * kAirOverWater;
    const float way = kDepth / std::sqrt(1.0f - sine * sine);
    const std::array<float, 3> attenuation{0.06f, 0.03f, 0.01f};
    for (int channel = 0; channel < 3; ++channel)
    {
        SCOPED_TRACE(::testing::Message() << "channel " << channel);
        ASSERT_GT(lit[channel], 0.1f) << "the sun lights the sphere";
        ASSERT_LT(lit[channel], 0.99f) << "the target holds the sphere's light unclipped";
        // Two levels of the 8-bit target, and the sphere's radius of depth.
        const float share = std::exp(-attenuation[channel] * way);
        EXPECT_NEAR(filtered[channel], lit[channel] * share, 2.0f / 255.0f + 0.02f * lit[channel]);
        EXPECT_NEAR(aired[channel], lit[channel], 1.0f / 255.0f);
    }
}

namespace
{

// The light-through scene: a slab 2 x 2 m and 1 cm deep faces the eye along -Z, and the light reaches its back from
// +Z, along the view. A box 0.3 m deep stands 0.5 m toward the light from the slab and covers the slab's left half
// (-X) from the light; the box draws in the shadow maps only.
constexpr float kSlabSide = 2.0f;
constexpr float kSlabDepth = 0.01f;
constexpr float kSlabEyeDistance = 6.0f;
constexpr float kSlabBlockerGap = 0.5f;
constexpr float kSlabBlockerDepth = 0.3f;
// The box's right edge stops this far left of the slab's middle, so that its penumbra stays off the right half.
constexpr float kSlabBlockerEdge = 0.1f;
// The box overhangs the slab by this much on its other three sides.
constexpr float kSlabBlockerOverhang = 0.3f;
// The read windows: their centers this far left and right of the slab's middle, and their half side in pixels.
constexpr float kSlabWindowOffset = 0.5f;
constexpr uint32 kSlabWindowHalf = 4u;
// The sun is dim enough that the glow does not clip the 8-bit target.
constexpr float kSlabSunIntensity = 0.5f;
// The lit sphere stands this far behind the slab (and 2.5 m below it).
constexpr float kSlabCasterBehind = 3.0f;
constexpr float kSlabThickness = 0.5f;
// The smallest glow, in linear red, that the open slab must show for the bounds to mean anything (4 levels of 8 bits).
constexpr double kSlabMinGlow = 4.0 / 255.0;

MaterialDocument SlabDocument(bool subsurface)
{
    MaterialDocument doc = OpaqueShapeDocument();
    doc.materialName = subsurface ? "LightThroughSlab" : "LightThroughSlabWithoutSubsurface";
    doc.properties["baseColor"] = std::vector<float>{0.2f, 0.2f, 0.2f, 1.0f};
    doc.properties["enableSubsurface"] = subsurface;
    doc.properties["subsurfaceColor"] = std::vector<float>{1.0f, 0.3f, 0.2f};
    doc.properties["thickness"] = kSlabThickness;
    return doc;
}

// The light-through frame: the slab drawn with `slabMaterial` on the cube mesh `cube`, with or without the box.
FarFrameSetup SlabSetup(MeshGPUHandle cube, const GUID& slabMaterial, bool blocker)
{
    const Mathematics::Vector3 center = LitQuadSphereCenter();
    FarFrameSetup setup;
    setup.Taa = false;
    setup.DrawFarRows = false;
    setup.PartsCast = false;
    setup.EyeDistance = kSlabEyeDistance;
    setup.EyeDirection = Mathematics::Vector3(0.0f, 0.0f, -1.0f);
    setup.SunDirection = Mathematics::Vector3(0.0f, 0.0f, -1.0f);
    // The lit sphere, which every kept frame shows, stands below the slab and out of the light that reaches it.
    setup.CasterCenter = center + Mathematics::Vector3(0.0f, -2.5f, kSlabCasterBehind);
    setup.SunIntensity = kSlabSunIntensity;

    FarFrameSetup::Shape slab;
    slab.Mesh = cube;
    slab.Material = slabMaterial;
    slab.Matrix = Mathematics::MakeTranslation(center) *
                  Mathematics::MakeScale(Mathematics::Vector3(kSlabSide, kSlabSide, kSlabDepth));
    setup.Shapes.push_back(slab);
    if (blocker)
    {
        const float left = -0.5f * kSlabSide - kSlabBlockerOverhang;
        const float right = -kSlabBlockerEdge;
        FarFrameSetup::Shape box;
        box.Mesh = cube;
        box.Casting = Components::ShadowCasting::ShadowsOnly;
        box.Matrix = Mathematics::MakeTranslation(
                         center + Mathematics::Vector3(0.5f * (left + right), 0.0f,
                                                       0.5f * kSlabDepth + kSlabBlockerGap + 0.5f * kSlabBlockerDepth)) *
                     Mathematics::MakeScale(Mathematics::Vector3(right - left, kSlabSide + 2.0f * kSlabBlockerOverhang,
                                                                 kSlabBlockerDepth));
        setup.Shapes.push_back(box);
    }
    return setup;
}

// The mean linear red of the window about the slab's front point `offsetX` right of its middle, in the last kept frame.
double SlabRed(const FarFrames& frames, float offsetX)
{
    const Mathematics::Vector3 center = LitQuadSphereCenter();
    const Mathematics::Vector3 eye = center + Mathematics::Vector3(0.0f, 0.0f, -kSlabEyeDistance);
    const auto pixel = LitQuadPixelOf(center + Mathematics::Vector3(offsetX, 0.0f, -0.5f * kSlabDepth), eye);
    const std::size_t last = frames.Colors.size() - 1u;
    double sum = 0.0;
    uint32 count = 0;
    for (uint32 y = pixel.second - kSlabWindowHalf; y <= pixel.second + kSlabWindowHalf; ++y)
        for (uint32 x = pixel.first - kSlabWindowHalf; x <= pixel.first + kSlabWindowHalf; ++x)
        {
            sum += frames.ColorAt(last, {x, y}).x;
            ++count;
        }
    return sum / count;
}

} // namespace

// Light through a thin slab with Subsurface on stops at another caster: a box between the sun and the slab's left
// half takes that half's glow, and the right half keeps its glow. The glow is the red above the same frame with
// Subsurface off. The sun's back read takes the cascades; spot and point lights are not drawn by this frame.
TEST_F(FarRepresentationGpu, LightThroughAThinSlabStopsAtAnotherCaster)
{
    MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    const GUID cubeModel = GUID::Generate();
    const MeshGPUHandle cube = meshes.RegisterSubmesh({cubeModel, 0u}, PrimitiveGenerator::GenerateCube(0.5f));
    const GUID through = RegisterMaterial(SlabDocument(true));
    const GUID without = RegisterMaterial(SlabDocument(false));
    const FarFrames covered = RenderFarFrames(SlabSetup(cube, through, true));
    const FarFrames open = RenderFarFrames(SlabSetup(cube, through, false));
    const FarFrames off = RenderFarFrames(SlabSetup(cube, without, true));
    FarFrameSetup unshadowedSetup = SlabSetup(cube, through, false);
    unshadowedSetup.SunCastsShadows = false;
    const FarFrames unshadowed = RenderFarFrames(unshadowedSetup);
    ASSERT_TRUE(covered.Rendered && open.Rendered && off.Rendered && unshadowed.Rendered)
        << "the slab did not draw within the frame limit";

    const double offLeft = SlabRed(off, -kSlabWindowOffset);
    const double offRight = SlabRed(off, kSlabWindowOffset);
    const double unshadowedLeftGlow = SlabRed(unshadowed, -kSlabWindowOffset) - offLeft;
    const double openLeftGlow = SlabRed(open, -kSlabWindowOffset) - offLeft;
    const double openRightGlow = SlabRed(open, kSlabWindowOffset) - offRight;
    const double coveredLeftGlow = SlabRed(covered, -kSlabWindowOffset) - offLeft;
    const double coveredRightGlow = SlabRed(covered, kSlabWindowOffset) - offRight;
    RecordProperty("SunUnshadowedLeftGlow", std::to_string(unshadowedLeftGlow));
    RecordProperty("SunOpenLeftGlow", std::to_string(openLeftGlow));
    RecordProperty("SunOpenRightGlow", std::to_string(openRightGlow));
    RecordProperty("SunCoveredLeftGlow", std::to_string(coveredLeftGlow));
    RecordProperty("SunCoveredRightGlow", std::to_string(coveredRightGlow));
    ASSERT_LT(SlabRed(open, kSlabWindowOffset), 0.99) << "the target holds the glow unclipped";
    ASSERT_GT(openLeftGlow, kSlabMinGlow) << "the open slab lets no light through: its own faces shadow the glow";
    ASSERT_GT(openRightGlow, kSlabMinGlow) << "the open slab lets no light through: its own faces shadow the glow";
    // The open slab glows as it does under a sun that casts no shadow: the shadow read where light enters does not
    // see the slab itself.
    EXPECT_NEAR(openLeftGlow, unshadowedLeftGlow, 0.05 * unshadowedLeftGlow)
        << "the open slab's glow is not the light through the slab: its own faces shadow part of it";
    // Dark is dark: the box's shadow takes the light through, to less than one 8-bit level of the open glow.
    EXPECT_LT(coveredLeftGlow, openLeftGlow / 255.0)
        << "the half behind the box glows: the light through does not take the shadow of another caster";
    // The box takes nothing beside it: the half that it leaves open keeps the open slab's glow.
    EXPECT_NEAR(coveredRightGlow, openRightGlow, 0.05 * openRightGlow)
        << "the half that the box leaves open lost glow: the shadow is read outside the box's shadow";
    meshes.UnregisterSubmesh({cubeModel, 0u});
}

// A face turned toward the sun lets no light through, also when it casts no shadow: the slab lit from the eye's side
// and casting nothing shows the same red with Subsurface on and off. Without the rule it keeps the transmission's floor
// (GE_SSS_AMBIENT), which a slab that casts loses to its own front.
TEST_F(FarRepresentationGpu, AThinSlabLitOnItsFrontLetsNoLightThrough)
{
    constexpr float kFrontSunIntensity = 3.0f;
    MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    const GUID cubeModel = GUID::Generate();
    const MeshGPUHandle cube = meshes.RegisterSubmesh({cubeModel, 0u}, PrimitiveGenerator::GenerateCube(0.5f));
    const GUID through = RegisterMaterial(SlabDocument(true));
    const GUID without = RegisterMaterial(SlabDocument(false));
    FarFrameSetup setup = SlabSetup(cube, through, false);
    setup.SunDirection = Mathematics::Vector3(0.0f, 0.0f, 1.0f);
    setup.SunIntensity = kFrontSunIntensity;
    setup.Shapes[0].Casting = Components::ShadowCasting::Off;
    const FarFrames lit = RenderFarFrames(setup);
    setup.Shapes[0].Material = without;
    const FarFrames off = RenderFarFrames(setup);
    ASSERT_TRUE(lit.Rendered && off.Rendered) << "the slab did not draw within the frame limit";

    const double glow = SlabRed(lit, kSlabWindowOffset) - SlabRed(off, kSlabWindowOffset);
    RecordProperty("FrontGlow", std::to_string(glow));
    ASSERT_LT(SlabRed(lit, kSlabWindowOffset), 0.99) << "the target holds the lit face unclipped";
    EXPECT_LT(std::abs(glow), kSlabMinGlow) << "the face toward the sun glows with light through it";
    meshes.UnregisterSubmesh({cubeModel, 0u});
}
