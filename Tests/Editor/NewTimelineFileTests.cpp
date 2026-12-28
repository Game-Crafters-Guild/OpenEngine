// The files of the Animation window: the file that the New Timeline command writes loads in the run
// time, a file that the loader refuses does not open and the log says why, a Save that cannot
// write its file keeps the file and the unsaved changes and says so, and a Save of an animation names
// the model that the window shows.

#include "Animation/AnimationTimeline.h"
#include "Animation/TimelineSerializer.h"
#include "AssetCore/GUID.h"
#include "Assets/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/SourceAssetSaveFailure.h"
#include "Core/Engine.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "Panels/Animation/AnimationWindowPanel.h"
#include "Panels/LaneClipModel.h"
#include "Panels/SaveSceneChangesModal.h"
#include "UIElementSearch.h"
#include "Panels/TimeComposite/TimeCompositeModel.h"
#include "Panels/TimeComposite/TimeCompositeTimelineBridge.h"
#include "SceneViewNoticeRecorder.h"
#include "ScopedReadOnlyFile.h"
#include "SharedEditorEngineTest.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

using namespace GameEngine;

namespace
{
std::string ReadWholeFile(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

// The name of the first field of `file` that `saved` does not have with the same value; empty when it has all of them.
std::string FirstLostField(const nlohmann::json& file, const nlohmann::json& saved, const std::string& name)
{
    if (file.is_object() && saved.is_object())
    {
        for (const auto& [key, value] : file.items())
        {
            const std::string field = name + "." + key;
            const std::string lost = saved.contains(key) ? FirstLostField(value, saved[key], field) : field;
            if (!lost.empty())
                return lost;
        }
        return {};
    }
    if (file.is_array() && saved.is_array() && file.size() == saved.size())
    {
        for (size_t index = 0; index < file.size(); ++index)
        {
            const std::string lost = FirstLostField(file[index], saved[index], std::format("{}[{}]", name, index));
            if (!lost.empty())
                return lost;
        }
        return {};
    }
    return file == saved ? std::string() : std::format("{}: {} is {} now", name, file.dump(), saved.dump());
}

// What the window writes when it opens a timeline or a clip set with `text` and saves it.
nlohmann::json OpenAndSave(const std::string& text, bool isTimeline = true)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("timeline_open_and_save")};
    const std::filesystem::path path = dir.Path() / (isTimeline ? "Intro.timeline" : "Combat.clipset");
    std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
    AnimationWindowPanel panel(isTimeline ? AnimationWindowPanel::PanelKind::Timeline
                                          : AnimationWindowPanel::PanelKind::ClipEditor);
    EXPECT_TRUE(panel.OpenAnimationAssetPath(path));
    EXPECT_TRUE(isTimeline ? panel.SaveCurrentTimeline() : panel.SaveCurrentClipSet());
    return nlohmann::json::parse(ReadWholeFile(path));
}

// Makes an edit in `panel`, which holds `path` open, and runs `save` while the file is read-only: the save fails,
// the file keeps its bytes, the edit stays unsaved, and one notice names the `kind` of the file.
void ExpectASaveThatCannotWriteKeepsTheEditAndSaysSo(AnimationWindowPanel& panel, const std::filesystem::path& path,
                                                     bool (AnimationWindowPanel::*save)(), const std::string& kind)
{
    const std::string old = ReadWholeFile(path);
    AnimationWindowPanel::PanelEditSnapshot edit;
    edit.MarkerTimes = {0.5f};
    panel.ApplyPanelEditSnapshot(edit);
    ASSERT_TRUE(panel.HasUnsavedChanges());
    Editor::TestStubs::SceneViewNoticeCount() = 0;
    Editor::TestStubs::LastSceneViewNotice().clear();
    bool saved = true;
    {
        const TestUtils::ScopedReadOnlyFile readOnly(path);
        saved = (panel.*save)();
    }
    Editor::NoteSourceAssetSaved(path);

    EXPECT_FALSE(saved);
    EXPECT_TRUE(panel.HasUnsavedChanges());
    EXPECT_EQ(ReadWholeFile(path), old);
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 1u);
    const std::string& notice = Editor::TestStubs::LastSceneViewNotice();
    EXPECT_NE(notice.find(kind + ": cannot write"), std::string::npos) << notice;
    EXPECT_NE(notice.find(path.filename().string()), std::string::npos) << notice;
}
} // namespace

// The animation names its model by a GUID that the project does not know, and the file at the path is used. A save in
// the window writes the GUID of that model, and keeps the path and the index as they were.
class AnimationSourceModel : public GameEngine::EditorTesting::SharedEditorEngineTest
{
};

TEST_F(AnimationSourceModel, ASaveNamesTheModelThatWasFoundByItsPath)
{
    AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    const std::filesystem::path root = registry.GetAssetRoot();
    const TestUtils::ScopedTempDir folder(root / ("AnimationSourceModel-" + GUID::Generate().ToString()));
    const std::filesystem::path model = folder.Path() / "knight.fbx";
    const std::filesystem::path walk = folder.Path() / "walk.anim";
    std::ofstream(model, std::ios::binary) << "model";
    const auto knight = registry.RegisterAssetByPath(model);
    ASSERT_TRUE(knight.IsOk());
    const std::string modelPath = PathToUtf8(model.lexically_relative(root));
    AnimationClip authored(GUID::Generate(), walk);
    authored.SetSource(AssetReference(GUID::Generate(), AssetType::Model, modelPath), 2);
    ASSERT_TRUE(authored.SaveToPath(walk));

    AnimationWindowPanel panel;
    ASSERT_TRUE(panel.OpenAnimation(walk));
    ASSERT_TRUE(panel.SaveCurrentClip());

    AnimationClip saved(GUID::Generate(), walk);
    ASSERT_TRUE(saved.Load());
    EXPECT_EQ(saved.GetSourceModel().guid, knight.Value());
    EXPECT_EQ(saved.GetSourceModel().path, modelPath);
    EXPECT_EQ(saved.GetSourceAnimationIndex(), 2u);
}

TEST(NewTimelineFile, TheFileTheNewTimelineCommandWritesLoadsInTheRunTime)
{
    // AnimationWindowPanel::CreateNewTimelineAtPath writes this document for a new timeline.
    const nlohmann::json written = Editor::SaveTimelineDocumentFromCompositeModel(TimeCompositeModel{});

    Animation::Timeline timeline;
    std::string error;
    EXPECT_TRUE(Animation::LoadTimelineFromJson(written, timeline, &error)) << error;
    EXPECT_TRUE(timeline.Tracks.empty());
}

// The Clip Editor says why a file does not open, as the Timeline window does.
TEST(ClipSetFileOpen, ARefusedFileDoesNotOpenAndTheLogSaysWhy)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clipset_open_refused")};
    const std::filesystem::path path = dir.Path() / "Combat.clipset";
    AnimationWindowPanel panel(AnimationWindowPanel::PanelKind::ClipEditor);
    for (const auto& [text, reason] : {std::pair{R"({"lanes": [{"name": 7}]})", "'lanes[0].name' is a number"},
                                       std::pair{R"({"lanes": )", "parse error"}})
    {
        std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
        std::vector<std::string> lines;
        {
            TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
            EXPECT_FALSE(panel.OpenAnimationAssetPath(path));
            Logger::Log::Flush();
        }
        const std::string line = TestLog::FirstLineContaining(lines, "does not open");
        EXPECT_NE(line.find("Combat.clipset"), std::string::npos) << line;
        EXPECT_NE(line.find(reason), std::string::npos) << line;
        const std::string notice = std::exchange(Editor::TestStubs::LastSceneViewNotice(), {});
        EXPECT_NE(notice.find("\"Combat.clipset\" does not open"), std::string::npos) << notice;
        EXPECT_NE(notice.find(reason), std::string::npos) << notice;
    }
}

TEST(ClipFileOpen, AFileThatIsNoClipSaysThatItDoesNotOpen)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("clip_open_refused")};
    const std::filesystem::path path = dir.Path() / "Walk.anim";
    std::ofstream(path, std::ios::binary | std::ios::trunc) << "no clip";
    AnimationWindowPanel panel(AnimationWindowPanel::PanelKind::Animation);
    Editor::TestStubs::LastSceneViewNotice().clear();
    EXPECT_FALSE(panel.OpenAnimationAssetPath(path));
    const std::string notice = std::exchange(Editor::TestStubs::LastSceneViewNotice(), {});
    EXPECT_NE(notice.find("\"Walk.anim\" does not open"), std::string::npos) << notice;
    EXPECT_TRUE(panel.KeepsRefusedFile(path)) << "another program opens too";

    // A model without an animation is no broken file. It has a program of its own, so the window says nothing.
    const std::filesystem::path model = dir.Path() / "Rock.gltf";
    std::ofstream(model, std::ios::binary | std::ios::trunc) << R"({"asset": {"version": "2.0"}})";
    EXPECT_FALSE(panel.OpenAnimationAssetPath(model));
    EXPECT_FALSE(panel.KeepsRefusedFile(model));
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(), "");
}

TEST(TimelineFileOpen, ARefusedFileDoesNotOpenAndTheLogSaysWhy)
{
    const std::filesystem::path dir = TestUtils::MakeUniqueTempDirectory("timeline_open_refused");
    std::filesystem::create_directories(dir);
    const std::filesystem::path path = dir / "Glow.timeline";
    std::ofstream(path, std::ios::binary | std::ios::trunc)
        << R"({"schemaVersion": 1, "tracks": [{"type": "property", "name": "Glow", "enabled": "yes"}]})";

    AnimationWindowPanel panel(AnimationWindowPanel::PanelKind::Timeline);
    std::vector<std::string> lines;
    bool opened = true;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        Logger::Log::Error("capture live");
        opened = panel.OpenAnimationAssetPath(path);
        Logger::Log::Flush();
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);

    EXPECT_FALSE(opened);
    ASSERT_NE(std::find(lines.begin(), lines.end(), "capture live"), lines.end()) << "the log capture saw nothing";
    const std::string line = TestLog::FirstLineContaining(lines, "does not open");
    EXPECT_NE(line.find("Glow.timeline"), std::string::npos) << line;
    EXPECT_NE(line.find("'enabled' is a string; write it as true or false"), std::string::npos) << line;
}

TEST(TimelineFileOpen, ARefusedOpenKeepsTheOpenTimelineAndSaveDoesNotEmptyIt)
{
    const std::filesystem::path dir = TestUtils::MakeUniqueTempDirectory("timeline_open_keeps");
    std::filesystem::create_directories(dir);
    const std::filesystem::path pathA = dir / "A.timeline";
    const std::filesystem::path pathB = dir / "B.timeline";
    std::ofstream(pathA, std::ios::binary | std::ios::trunc)
        << R"({"schemaVersion": 1, "tracks": [{"type": "property", "name": "Glow", "enabled": true}]})";
    std::ofstream(pathB, std::ios::binary | std::ios::trunc)
        << R"({"schemaVersion": 1, "tracks": [{"type": "property", "name": "Glow", "enabled": "yes"}]})";

    AnimationWindowPanel panel(AnimationWindowPanel::PanelKind::Timeline);
    const bool openedA = panel.OpenAnimationAssetPath(pathA);
    const bool openedB = panel.OpenAnimationAssetPath(pathB);
    const bool saved = panel.SaveCurrentTimeline();

    std::string text;
    {
        std::ifstream file(pathA, std::ios::binary);
        text.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);

    EXPECT_TRUE(openedA);
    EXPECT_FALSE(openedB);
    EXPECT_TRUE(saved);
    Animation::Timeline timeline;
    std::string error;
    ASSERT_TRUE(Animation::LoadTimelineFromJson(nlohmann::json::parse(text), timeline, &error)) << error;
    ASSERT_EQ(timeline.Tracks.size(), 1u);
    EXPECT_EQ(timeline.Tracks.front().Name, "Glow");
}

// The sound of a video moves with it, because both are in one group. A save and the next open keep the group and how the
// sound follows.
TEST(TimelineFileOpen, ASaveKeepsTheLinkOfASoundToItsVideo)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("timeline_sound_link")};
    const std::filesystem::path path = dir.Path() / "Intro.timeline";
    std::ofstream(path, std::ios::binary | std::ios::trunc) << R"({"schemaVersion": 1, "tracks": []})";
    AnimationWindowPanel panel(AnimationWindowPanel::PanelKind::Timeline);
    ASSERT_TRUE(panel.OpenAnimationAssetPath(path));
    AnimationWindowPanel::PanelEditSnapshot edit;
    std::vector<CompositeTrack>& tracks = edit.CompositeModel.tracks;
    tracks.resize(3);
    const GUID group = GUID::Generate();
    tracks[0].type = CompositeTrackType::Video;
    tracks[0].clips.emplace_back().linkedMediaGroupGuid = group;
    tracks[1].type = CompositeTrackType::Audio;
    tracks[1].mediaSyncMode = CompositeMediaSyncMode::KeepOffset;
    tracks[1].clips.resize(3);
    tracks[1].clips[2].linkedMediaOffsetSeconds = 0.5f;
    tracks[1].clips[1].linkedMediaGroupGuid = group;
    tracks[1].clips[1].linkedMediaOffsetSeconds = 0.25f;
    tracks[2].type = CompositeTrackType::Audio;
    tracks[2].syncLinkedVideo = false;
    panel.ApplyPanelEditSnapshot(edit);
    ASSERT_TRUE(panel.SaveCurrentTimeline());

    const nlohmann::json saved = nlohmann::json::parse(ReadWholeFile(path));
    TimeCompositeModel read;
    std::string error;
    ASSERT_TRUE(Editor::LoadCompositeModelFromTimelineDocument(saved, read, &error)) << error;
    ASSERT_EQ(read.tracks.size(), 3u);
    const CompositeTrack& sound = read.tracks[1];
    ASSERT_EQ(sound.clips.size(), 3u);
    EXPECT_EQ(sound.mediaSyncMode, CompositeMediaSyncMode::KeepOffset);
    EXPECT_TRUE(sound.syncLinkedVideo);
    EXPECT_TRUE(sound.clips[0].linkedMediaGroupGuid.IsNull());
    EXPECT_EQ(sound.clips[1].linkedMediaGroupGuid, group);
    EXPECT_FLOAT_EQ(sound.clips[1].linkedMediaOffsetSeconds, 0.25f);
    EXPECT_FLOAT_EQ(sound.clips[2].linkedMediaOffsetSeconds, 0.5f) << "an offset without a group";
    EXPECT_FALSE(read.tracks[2].syncLinkedVideo);
    ASSERT_EQ(read.tracks[0].clips.size(), 1u);
    EXPECT_EQ(read.tracks[0].clips[0].linkedMediaGroupGuid, group);

    Animation::Timeline played;
    EXPECT_TRUE(Animation::LoadTimelineFromJson(saved, played, &error)) << "the run time refuses the file: " << error;
}

TEST(TimelineFileOpen, ASaveKeepsWhatAClipPlays)
{
    for (const char* asset : {"Animation", "Timeline", "ClipSet", "Audio", "AnimationController"})
    {
        const nlohmann::json saved = OpenAndSave(
            std::format(R"({{"tracks": [{{"type": "animation", "clips": [{{"assetType": "{}"}}]}}]}})", asset));
        EXPECT_EQ(saved["tracks"][0]["clips"][0]["assetType"], asset);
    }
}

// Each field of the format, with a value that is not its default, in a track that the run time plays and in a video track.
TEST(TimelineFileOpen, ASaveKeepsEachFieldOfTheFile)
{
    const std::string file = R"({"schemaVersion": 1, "assetType": "Timeline", "tracks": [
        {"type": "animation", "name": "Body", "targetPath": "Root", "propertyPath": "Pose", "color": 4278255360,
         "enabled": false, "imported": true, "updateMode": "capture", "interpolation": "cubic", "loopWrap": false,
         "useBlend": false, "markers": [{"time": 0.5, "name": "Hit"}],
         "clips": [{"clipGuid": "01234567-89ab-cdef-0123-456789abcdef", "assetType": "Timeline", "name": "Cut",
                    "sourcePath": "Cuts/Gr\u00f6\u00dfe.timeline", "offsetOnTimeline": 1.5, "inTime": 0.25, "outTime": 2.25,
                    "muted": true, "fadeInDuration": 0.5, "fadeOutDuration": 0.75,
                    "markers": [{"time": 0.25, "name": "Step"}]}],
         "animationKeys": [{"time": 0.5, "animationName": "Wave", "animationGuid": "11234567-89ab-cdef-0123-456789abcdef",
                            "sourcePath": "Wave.anim", "speedScale": 1.5}]},
        {"type": "audio", "useBlend": false, "updateMode": "discrete", "interpolation": "nearest",
         "editorOnly": {"syncLinkedVideo": false, "syncMode": "keepOffset"},
         "clips": [{"assetType": "Audio", "editorOnly": {"linkedMediaGroupGuid": "21234567-89ab-cdef-0123-456789abcdef",
                                                         "linkedMediaOffsetSeconds": 0.25}}],
         "audioKeys": [{"time": 1.0, "audioGuid": "31234567-89ab-cdef-0123-456789abcdef", "sourcePath": "Rain.wav",
                        "name": "Rain", "startOffset": 0.25, "endOffset": 0.5, "volumeDb": -6.0, "pitchScale": 1.25}]},
        {"type": "method", "methodKeys": [{"time": 0.5, "methodName": "Open", "arguments": "door",
                                           "typedArguments": [{"type": "float", "value": "2"}]}]},
        {"type": "bezier", "valueKeys": [{"time": 0.5, "value": [1.0, 2.0], "componentCount": 2, "label": "mid",
                                          "inHandle": [-0.25, 0.5], "outHandle": [0.25, -0.5], "handleMode": "free"}]}],
        "editorOnly": {"videoTracks": [
        {"type": "video", "row": 1, "name": "Film", "targetPath": "Screen", "propertyPath": "Picture", "color": 4278255360,
         "enabled": false, "imported": true, "updateMode": "discrete", "interpolation": "nearest", "loopWrap": false,
         "markers": [{"time": 0.5, "name": "Cut"}],
         "clips": [{"clipGuid": "41234567-89ab-cdef-0123-456789abcdef", "name": "Storm", "sourcePath": "Gr\u00f6\u00dfe.mp4",
                    "linkedMediaGroupGuid": "21234567-89ab-cdef-0123-456789abcdef", "linkedMediaOffsetSeconds": 0.5,
                    "offsetOnTimeline": 1.5, "inTime": 0.25, "outTime": 2.25, "muted": true, "fadeInDuration": 0.5,
                    "fadeOutDuration": 0.75, "markers": [{"time": 0.25, "name": "Step"}]}]},
        {"type": "video", "color": 0}]}})";
    EXPECT_EQ(FirstLostField(nlohmann::json::parse(file), OpenAndSave(file), "file"), "");
}

// The rows of the window, from the first one down: a save and an open keep a video track between the others.
TEST(TimelineFileOpen, ASaveKeepsTheRowOfAVideoTrack)
{
    TimeCompositeModel model;
    const auto add = [&model](CompositeTrackType type, const char* name)
    {
        CompositeTrack& track = model.tracks.emplace_back();
        track.type = type;
        track.name = name;
    };
    const auto namesOf = [](const TimeCompositeModel& shown)
    {
        std::string names;
        for (const CompositeTrack& track : shown.tracks)
            names += track.name + " ";
        return names;
    };
    add(CompositeTrackType::Animation, "Body");
    add(CompositeTrackType::Video, "Film");
    const nlohmann::json behind = Editor::SaveTimelineDocumentFromCompositeModel(model);
    EXPECT_FALSE(behind["editorOnly"]["videoTracks"][0].contains("row")) << "a file of today would change at its next save";

    add(CompositeTrackType::Audio, "Rain");
    add(CompositeTrackType::Video, "Titles");
    const nlohmann::json between = Editor::SaveTimelineDocumentFromCompositeModel(model);
    TimeCompositeModel read;
    std::string error;
    ASSERT_TRUE(Editor::LoadCompositeModelFromTimelineDocument(between, read, &error)) << error;
    EXPECT_EQ(namesOf(read), "Body Film Rain Titles ");

    // The rows of a file stand in any order, and a row that is not there any more is the last one.
    const nlohmann::json unordered = nlohmann::json::parse(R"({"tracks": [{"name": "Body"}], "editorOnly": {"videoTracks": [
        {"row": 9, "name": "Last"}, {"row": 1, "name": "Second"}, {"row": 0, "name": "First"}]}})");
    ASSERT_TRUE(Editor::LoadCompositeModelFromTimelineDocument(unordered, read, &error)) << error;
    EXPECT_EQ(namesOf(read), "First Second Body Last ");
}

// Each field of the format, with a value that is not its default.
TEST(ClipSetFileOpen, ASaveKeepsEachFieldOfTheFile)
{
    const std::string file = R"({"schemaVersion": 1, "assetType": "ClipSet", "lanes": [
        {"name": "Combat", "color": 0, "markers": [{"time": 0.5, "name": "Hit"}],
         "clips": [{"clipGuid": "01234567-89ab-cdef-0123-456789abcdef", "name": "Slash", "startTimeOnLane": 1.5, "scale": 2.0,
                    "sourceDuration": 3.5, "loopCount": 4, "muted": true, "fadeInDuration": 0.5, "fadeOutDuration": 0.75,
                    "markers": [{"time": 0.25, "name": "Step"}]}]}]})";
    EXPECT_EQ(FirstLostField(nlohmann::json::parse(file), OpenAndSave(file, /*isTimeline*/ false), "file"), "");
}

// A field of a newer editor, or one with a typing error. It has no effect, so the user hears where it is.
TEST(ClipSetFileOpen, ASaveKeepsTheFieldsThatTheEditorDoesNotKnow)
{
    const std::string file = R"({"schemaVersion": 1, "assetType": "ClipSet", "author": {"team": "Motion"}, "lanes": [
        {"name": "Combat", "tint": 1, "markers": [{"time": 0.5, "name": "Hit", "at": 2}],
         "clips": [{"name": "Slash", "sped": 2.0, "markers": [{"time": 0.25, "name": "Step", "tags": ["left"]}]}]}]})";
    Editor::TestStubs::LastSceneViewNotice().clear();
    EXPECT_EQ(FirstLostField(nlohmann::json::parse(file), OpenAndSave(file, /*isTimeline*/ false), "file"), "");
    const std::string notice = std::exchange(Editor::TestStubs::LastSceneViewNotice(), {});
    for (const char* place : {"author", "lanes[0].tint", "lanes[0].markers[0].at", "lanes[0].clips[0].sped",
                              "lanes[0].clips[0].markers[0].tags"})
        EXPECT_NE(notice.find(place), std::string::npos) << place << "\n" << notice;

    LaneClipModel model;
    std::string error;
    ASSERT_TRUE(DeserializeLaneClipModel(nlohmann::json::parse(file), model, error)) << error;
    model.lanes[0].clips.push_back(model.lanes[0].clips[0]);
    EXPECT_EQ(SerializeLaneClipModel(model)["lanes"][0]["clips"][1]["sped"], 2.0) << "a copy of the clip lost the field";
}

TEST(ClipSetFileOpen, TheNoticeNamesTheFirstUnknownFieldsAndTheLogAll)
{
    nlohmann::json file = nlohmann::json::parse(R"({"lanes": [{"clips": []}]})");
    for (int clip = 0; clip < 6; ++clip)
        file["lanes"][0]["clips"].push_back(nlohmann::json::parse(R"({"sped": 2.0})"));
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        (void)OpenAndSave(file.dump(), /*isTimeline*/ false);
        Logger::Log::Flush();
    }
    const std::string line = TestLog::FirstLineContaining(lines, "does not know");
    EXPECT_NE(line.find("lanes[0].clips[5].sped"), std::string::npos) << line;
    const std::string notice = std::exchange(Editor::TestStubs::LastSceneViewNotice(), {});
    EXPECT_NE(notice.find("lanes[0].clips[4].sped and 1 more"), std::string::npos) << notice;
    EXPECT_EQ(notice.find("clips[5]"), std::string::npos) << notice;
}

TEST(ClipSetFileOpen, AValueThatTheEditorCannotReadRefusesTheFile)
{
    struct Case
    {
        const char* File;
        const char* Reason;
    };
    const Case cases[] = {
        {R"([])", "the file's JSON is an array; write it as an object"},
        {R"({"schemaVersion": 2, "layers": []})", "'schemaVersion' is 2; write it as 1"},
        {R"({"assetType": "Timeline"})", "'assetType' is \"Timeline\"; write it as \"ClipSet\""},
        {R"({"lanes": {}})", "'lanes' is an object; write it as [...]"},
        {R"({"lanes": [{}, {"clips": [{"clipGuid": "slash"}]}]})", "'lanes[1].clips[0].clipGuid' is \"slash\"; write it as xxxx"},
        {R"({"lanes": [{"clips": [{"loopCount": "twice"}]}]})", "'lanes[0].clips[0].loopCount' is a string"},
        {R"({"lanes": ["Combat"]})", "'lanes[0]' is a string; write it as an object"},
    };
    for (const Case& refused : cases)
    {
        LaneClipModel open;
        open.lanes.emplace_back().name = "Open";
        std::string error;
        EXPECT_FALSE(DeserializeLaneClipModel(nlohmann::json::parse(refused.File), open, error)) << refused.File;
        EXPECT_NE(error.find(refused.Reason), std::string::npos) << refused.File << "\n" << error;
        ASSERT_EQ(open.lanes.size(), 1u) << "the refused file changed the open clip set";
    }
}

// A save would drop a field that the editor does not know, and change a value that it cannot read. So the file does not
// open, and the reason names the field.
TEST(TimelineFileOpen, AnUnknownFieldOfTheEditorsPartRefusesTheFile)
{
    struct Case
    {
        const char* File;
        const char* Reason;
    };
    const Case cases[] = {
        {R"({"tracks": [], "editorOnly": {"videoTrack": []}})", "\"videoTrack\" in 'editorOnly' is not a field"},
        {R"({"tracks": [], "editorOnly": {"videoTracks": {}}})", "'editorOnly.videoTracks' is an object; write it as [...]"},
        {R"({"tracks": [], "editorOnly": []})", "'editorOnly' is an array; write it as an object"},
        {R"({"tracks": [{"type": "audio", "editorOnly": {"syncMod": "lock"}}]})",
         "\"syncMod\" in 'tracks[0].editorOnly' is not a field"},
        {R"({"tracks": [{"type": "audio", "editorOnly": {"syncMode": "loose"}}]})",
         "'tracks[0].editorOnly.syncMode' is \"loose\"; write it as \"lock\" or \"keepOffset\""},
        {R"({"tracks": [{"type": "audio", "clips": [{}, {"editorOnly": {"linkedMediaGroupGuid": "cut"}}]}]})",
         "'tracks[0].clips[1].editorOnly.linkedMediaGroupGuid' is \"cut\"; write it as xxxxxxxx"},
        {R"({"tracks": [], "editorOnly": {"videoTracks": [{"type": "vidoe"}]}})",
         "'editorOnly.videoTracks[0].type' is \"vidoe\"; write it as \"video\""},
        {R"({"tracks": [], "editorOnly": {"videoTracks": ["Film"]}})", "'editorOnly.videoTracks[0]' is a string"},
        {R"({"tracks": [], "editorOnly": {"videoTracks": [{"clips": ["Storm"]}]}})",
         "'editorOnly.videoTracks[0].clips[0]' is a string"},
        {R"({"tracks": [], "editorOnly": {"videoTracks": [{}, {"clips": [{"volume": 1.0}]}]}})",
         "\"volume\" in 'editorOnly.videoTracks[1].clips[0]' is not a field"},
        // A clip of another track has these two fields. A video clip has its link beside the other fields, and no asset type.
        {R"({"tracks": [], "editorOnly": {"videoTracks": [{"clips": [{"editorOnly": {}}]}]}})",
         "\"editorOnly\" in 'editorOnly.videoTracks[0].clips[0]' is not a field"},
        {R"({"tracks": [], "editorOnly": {"videoTracks": [{"clips": [{"assetType": "Timeline"}]}]}})",
         "\"assetType\" in 'editorOnly.videoTracks[0].clips[0]' is not a field"},
        {R"({"tracks": [], "editorOnly": {"videoTracks": [{"editorOnly": {"syncMode": "lock"}}]}})",
         "\"editorOnly\" in 'editorOnly.videoTracks[0]' is not a field"},
        {R"({"tracks": [], "editorOnly": {"videoTracks": [{}, {"name": "Film", "markers": [{"name": "Cut"}]}]}})",
         "editorOnly.videoTracks: track 1 \"Film\": 'markers[0].time' is missing"},
    };
    for (const Case& refused : cases)
    {
        TimeCompositeModel open;
        open.tracks.emplace_back().name = "Open";
        std::string error;
        EXPECT_FALSE(Editor::LoadCompositeModelFromTimelineDocument(nlohmann::json::parse(refused.File), open, &error))
            << refused.File;
        EXPECT_NE(error.find(refused.Reason), std::string::npos) << refused.File << "\n" << error;
        ASSERT_EQ(open.tracks.size(), 1u);
        EXPECT_EQ(open.tracks[0].name, "Open") << "the refused file changed the open timeline";
    }
}

// A timeline save puts a new file in place of the old one and never writes into it, so a save that fails keeps the
// old timeline whole: a hard link to the old file keeps its bytes. The file takes the LF line ends of the text assets.
TEST(TimelineFileOpen, ASaveReplacesTheTimelineFileAndDoesNotWriteIntoIt)
{
    const std::filesystem::path dir = TestUtils::MakeUniqueTempDirectory("timeline_save_replaces");
    std::filesystem::create_directories(dir);
    const std::filesystem::path path = dir / "A.timeline";
    const std::string old = R"({"schemaVersion": 1, "tracks": [{"type": "property", "name": "Glow", "enabled": true}]})";
    std::ofstream(path, std::ios::binary | std::ios::trunc) << old;
    std::filesystem::create_hard_link(path, dir / "A.link");

    AnimationWindowPanel panel(AnimationWindowPanel::PanelKind::Timeline);
    const bool opened = panel.OpenAnimationAssetPath(path);
    const bool saved = panel.SaveCurrentTimeline();

    std::string linked;
    std::string text;
    {
        std::ifstream link(dir / "A.link", std::ios::binary);
        linked.assign(std::istreambuf_iterator<char>(link), std::istreambuf_iterator<char>());
        std::ifstream file(path, std::ios::binary);
        text.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);

    EXPECT_TRUE(opened);
    EXPECT_TRUE(saved);
    EXPECT_EQ(linked, old);
    EXPECT_NE(text, old);
    EXPECT_EQ(text.find('\r'), std::string::npos);
}

TEST(AnimationAssetSave, ATimelineThatCannotBeWrittenStaysUnsavedAndSaysSo)
{
    const std::filesystem::path dir = TestUtils::MakeUniqueTempDirectory("timeline_save_refused");
    std::filesystem::create_directories(dir);
    const std::filesystem::path path = dir / "Intro.timeline";
    std::ofstream(path, std::ios::binary | std::ios::trunc)
        << Editor::SaveTimelineDocumentFromCompositeModel(TimeCompositeModel{}).dump();
    AnimationWindowPanel panel(AnimationWindowPanel::PanelKind::Timeline);
    ASSERT_TRUE(panel.OpenAnimationAssetPath(path));

    ExpectASaveThatCannotWriteKeepsTheEditAndSaysSo(panel, path, &AnimationWindowPanel::SaveCurrentTimeline, "Timeline");
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST(AnimationAssetSave, AClipSetThatCannotBeWrittenStaysUnsavedAndSaysSo)
{
    const std::filesystem::path dir = TestUtils::MakeUniqueTempDirectory("clipset_save_refused");
    std::filesystem::create_directories(dir);
    const std::filesystem::path path = dir / "Combat.clipset";
    std::ofstream(path, std::ios::binary | std::ios::trunc) << SerializeLaneClipModel(LaneClipModel{}).dump();
    AnimationWindowPanel panel(AnimationWindowPanel::PanelKind::ClipEditor);
    ASSERT_TRUE(panel.OpenAnimationAssetPath(path));

    ExpectASaveThatCannotWriteKeepsTheEditAndSaysSo(panel, path, &AnimationWindowPanel::SaveCurrentClipSet, "Clip Set");
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// The open of another file of the kind that has unsaved changes asks first, so the window keeps the open file.
TEST(AnimationAssetOpen, AnOpenDoesNotDropTheUnsavedChangesOfATimelineOrAClipSet)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("animation_open_unsaved")};
    for (const bool isTimeline : {true, false})
    {
        SCOPED_TRACE(isTimeline ? "timeline" : "clip set");
        const std::string extension = isTimeline ? ".timeline" : ".clipset";
        const std::filesystem::path first = dir.Path() / ("First" + extension);
        const std::filesystem::path second = dir.Path() / ("Second" + extension);
        for (const std::filesystem::path& path : {first, second})
            std::ofstream(path, std::ios::binary | std::ios::trunc)
                << (isTimeline ? Editor::SaveTimelineDocumentFromCompositeModel(TimeCompositeModel{})
                               : SerializeLaneClipModel(LaneClipModel{}))
                       .dump();
        AnimationWindowPanel panel(isTimeline ? AnimationWindowPanel::PanelKind::Timeline
                                              : AnimationWindowPanel::PanelKind::ClipEditor);
        ASSERT_TRUE(panel.OpenAnimationAssetPath(first));
        AnimationWindowPanel::PanelEditSnapshot edit;
        edit.CompositeModel.tracks.emplace_back().name = "Added";
        edit.LaneModel.lanes.emplace_back().name = "Added";
        panel.ApplyPanelEditSnapshot(edit);
        ASSERT_TRUE(panel.HasUnsavedChanges());

        ASSERT_FALSE(panel.OpenAnimationAssetPath(second)) << "the open asked nothing";
        EXPECT_TRUE(panel.IsAskingAboutUnsavedChanges());
        EXPECT_TRUE(panel.HasUnsavedChanges()) << "the changes are lost";
        auto* question = ::EditorTesting::FindFirst<SaveSceneChangesModal>(panel);
        ASSERT_NE(question, nullptr);
        question->ChooseSave();
        EXPECT_FALSE(panel.IsAskingAboutUnsavedChanges());
        EXPECT_NE(ReadWholeFile(first).find("Added"), std::string::npos) << "Save did not write the open file";
        EXPECT_EQ(ReadWholeFile(second).find("Added"), std::string::npos) << "Save wrote the other file";
        EXPECT_FALSE(panel.HasUnsavedChanges());
    }
}
