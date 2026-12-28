#include <gtest/gtest.h>

#include "TestTempDir.h"
#include "Video/VideoWriter.h"

#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

using namespace GameEngine::Video;

namespace
{

constexpr uint32_t kPatchWidth = 64;
constexpr uint32_t kHeight = 128;
constexpr uint32_t kBytesPerPixel = 4;
constexpr uint32_t kFrameCount = 8;

struct Rgb
{
    int Red = 0;
    int Green = 0;
    int Blue = 0;
};

// Saturated colors shift the most between the BT.601 and the BT.709 matrix, by up to 24 of 255.
constexpr std::array kPatches = {Rgb{255, 0, 0},   Rgb{0, 255, 0},   Rgb{0, 0, 255},    Rgb{128, 128, 128},
                                 Rgb{200, 120, 40}, Rgb{40, 120, 200}, Rgb{230, 230, 230}, Rgb{64, 64, 64}};
constexpr uint32_t kWidth = kPatchWidth * static_cast<uint32_t>(kPatches.size());

std::vector<uint8_t> MakePatchFrame()
{
    std::vector<uint8_t> pixels(static_cast<size_t>(kWidth) * kHeight * kBytesPerPixel);
    for (uint32_t row = 0; row < kHeight; ++row)
    {
        for (uint32_t column = 0; column < kWidth; ++column)
        {
            const Rgb& patch = kPatches[column / kPatchWidth];
            uint8_t* pixel = pixels.data() + (static_cast<size_t>(row) * kWidth + column) * kBytesPerPixel;
            pixel[0] = static_cast<uint8_t>(patch.Red);
            pixel[1] = static_cast<uint8_t>(patch.Green);
            pixel[2] = static_cast<uint8_t>(patch.Blue);
            pixel[3] = 255;
        }
    }
    return pixels;
}

bool WritePatchMovie(const std::string& path, VideoCodec codec, std::string& error)
{
    VideoWriterOptions options;
    options.path = path;
    options.width = kWidth;
    options.height = kHeight;
    options.fps = 30.0;
    options.codec = codec;
    options.recordAudio = false;
    options.requireHardwareAcceleration = false;

    const std::vector<uint8_t> pixels = MakePatchFrame();
    VideoFrameView frame;
    frame.Pixels = pixels.data();
    frame.Width = kWidth;
    frame.Height = kHeight;
    frame.StrideBytes = kWidth * kBytesPerPixel;
    frame.Format = VideoPixelFormat::RGBA8;

    VideoWriter writer;
    bool written = writer.Open(options);
    for (uint32_t i = 0; written && i < kFrameCount; ++i)
        written = writer.WriteFrame(frame);
    written = written && writer.Close();
    error = writer.GetLastError();
    return written;
}

struct ReadMovie
{
    std::string Primaries;
    std::string Transfer;
    std::string Matrix;
    std::vector<Rgb> Patches; // decoded with the BT.709 matrix, whatever the tags say
};

std::string Extension(CMFormatDescriptionRef format, CFStringRef key)
{
    const auto value = static_cast<CFStringRef>(CMFormatDescriptionGetExtension(format, key));
    return value ? std::string([(__bridge NSString*)value UTF8String]) : std::string("none");
}

int ToCode(double value)
{
    return static_cast<int>(std::clamp(value, 0.0, 255.0) + 0.5);
}

// Reads the stored YCbCr of the first frame, so no reader's guess at the colors is in the result.
ReadMovie Read(const std::string& path)
{
    ReadMovie movie;
    NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]];
    AVURLAsset* asset = [AVURLAsset URLAssetWithURL:url options:nil];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    AVAssetTrack* track = [asset tracksWithMediaType:AVMediaTypeVideo].firstObject;
#pragma clang diagnostic pop
    if (!track)
        return movie;

    const auto format = (__bridge CMFormatDescriptionRef)track.formatDescriptions.firstObject;
    movie.Primaries = Extension(format, kCMFormatDescriptionExtension_ColorPrimaries);
    movie.Transfer = Extension(format, kCMFormatDescriptionExtension_TransferFunction);
    movie.Matrix = Extension(format, kCMFormatDescriptionExtension_YCbCrMatrix);

    AVAssetReader* reader = [AVAssetReader assetReaderWithAsset:asset error:nil];
    NSDictionary* settings =
        @{(NSString*)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)};
    AVAssetReaderTrackOutput* output = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track
                                                                                  outputSettings:settings];
    [reader addOutput:output];
    if (![reader startReading])
        return movie;
    CMSampleBufferRef sample = [output copyNextSampleBuffer];
    if (!sample)
        return movie;

    CVPixelBufferRef pixels = CMSampleBufferGetImageBuffer(sample);
    CVPixelBufferLockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly);
    const auto* luma = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixels, 0));
    const auto* chroma = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixels, 1));
    const size_t lumaStride = CVPixelBufferGetBytesPerRowOfPlane(pixels, 0);
    const size_t chromaStride = CVPixelBufferGetBytesPerRowOfPlane(pixels, 1);
    for (size_t patch = 0; patch < kPatches.size(); ++patch)
    {
        const size_t column = patch * kPatchWidth + kPatchWidth / 2;
        const size_t row = kHeight / 2;
        const double y = (luma[row * lumaStride + column] - 16) * 255.0 / 219.0;
        const uint8_t* pair = chroma + row / 2 * chromaStride + column / 2 * 2;
        const double blueDifference = (pair[0] - 128) * 255.0 / 224.0;
        const double redDifference = (pair[1] - 128) * 255.0 / 224.0;
        movie.Patches.push_back({ToCode(y + 1.5748 * redDifference),
                                 ToCode(y - 0.1873 * blueDifference - 0.4681 * redDifference),
                                 ToCode(y + 1.8556 * blueDifference)});
    }
    CVPixelBufferUnlockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly);
    CFRelease(sample);
    return movie;
}

std::string Name(CFStringRef value)
{
    return [(__bridge NSString*)value UTF8String];
}

} // namespace

// The tags and the stored matrix belong together: a reader that follows the tags gets the frame's colors back.
TEST(VideoWriterColorTests, AnSdrMovieNamesTheColorsThatItsFramesHave)
{
    struct Case
    {
        VideoCodec Codec;
        const char* File;
    };
    for (const Case& movieCase : {Case{VideoCodec::H264, "h264.mp4"}, Case{VideoCodec::HEVC, "hevc.mp4"},
                                  Case{VideoCodec::ProRes422, "prores.mov"}})
    {
        SCOPED_TRACE(movieCase.File);
        const GameEngine::TestUtils::ScopedTempDir folder(
            GameEngine::TestUtils::MakeUniqueTempDirectory("video-writer-color"));
        const std::string path = (folder.Path() / movieCase.File).string();
        std::string error;
        ASSERT_TRUE(WritePatchMovie(path, movieCase.Codec, error)) << error;

        const ReadMovie movie = Read(path);
        EXPECT_EQ(movie.Primaries, Name(kCMFormatDescriptionColorPrimaries_ITU_R_709_2));
        EXPECT_EQ(movie.Transfer, Name(kCMFormatDescriptionTransferFunction_sRGB));
        EXPECT_EQ(movie.Matrix, Name(kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2));

        ASSERT_EQ(movie.Patches.size(), kPatches.size());
        constexpr int kCodingError = 4;
        for (size_t i = 0; i < kPatches.size(); ++i)
        {
            EXPECT_NEAR(movie.Patches[i].Red, kPatches[i].Red, kCodingError) << "patch " << i;
            EXPECT_NEAR(movie.Patches[i].Green, kPatches[i].Green, kCodingError) << "patch " << i;
            EXPECT_NEAR(movie.Patches[i].Blue, kPatches[i].Blue, kCodingError) << "patch " << i;
        }
    }
}
