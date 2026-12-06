#pragma once

// CreateTexture against the device's texture limits, for each backend's running-device test: a texture at each
// limit is made, and a texture one past each limit is refused with one error that names it and the limit.

#include "LogCapture.h"
#include "Rendering/Core/Device.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

namespace GameEngine::Rendering::Tests
{

// A texture one past a limit and the words its refusal must hold.
struct TexturePastALimit
{
    TextureDesc Desc;
    std::string AskedSize;
    std::string Limit;
};

inline void ExpectCreateTextureHoldsToTheTextureLimits(IDevice& device)
{
    const RenderingDeviceCapabilities& caps = device.GetCapabilities();
    TextureDesc wide{};
    wide.width = caps.maxTextureDimension2D;
    wide.format = static_cast<uint32_t>(TextureFormat::R8_UNORM);
    wide.usage = static_cast<uint32_t>(TextureUsage::ShaderResource);
    wide.debugName = "Test.Widest2D";
    TextureDesc layered = wide;
    layered.width = 1;
    layered.arrayLayers = caps.maxTextureArrayLayers;
    layered.debugName = "Test.MostLayers";
    TextureDesc deep = wide;
    deep.width = 1;
    deep.depth = caps.maxTextureDimension3D;
    deep.debugName = "Test.Deepest3D";
    TextureDesc wide3D = deep;
    wide3D.width = caps.maxTextureDimension3D;
    wide3D.depth = 2;
    wide3D.debugName = "Test.Widest3D";
    TextureDesc wideVolume = wide3D;
    wideVolume.depth = 1;
    wideVolume.flags = TextureCreateFlags::Volume;
    wideVolume.debugName = "Test.WidestVolumeOfDepth1";

    std::vector<TexturePastALimit> pastLimits{
        {wide, std::to_string(caps.maxTextureDimension2D + 1) + "x1x1",
         "maxTextureDimension2D of " + std::to_string(caps.maxTextureDimension2D)},
        {layered, std::to_string(caps.maxTextureArrayLayers + 1) + " array layers",
         "maxTextureArrayLayers of " + std::to_string(caps.maxTextureArrayLayers)},
        {deep, "1x1x" + std::to_string(caps.maxTextureDimension3D + 1),
         "maxTextureDimension3D of " + std::to_string(caps.maxTextureDimension3D)},
        {wide3D, std::to_string(caps.maxTextureDimension3D + 1) + "x1x2",
         "maxTextureDimension3D of " + std::to_string(caps.maxTextureDimension3D)},
        {wideVolume, std::to_string(caps.maxTextureDimension3D + 1) + "x1x1",
         "maxTextureDimension3D of " + std::to_string(caps.maxTextureDimension3D)}};
    pastLimits[0].Desc.width += 1;
    pastLimits[0].Desc.debugName = "Test.PastWidest2D";
    pastLimits[1].Desc.arrayLayers += 1;
    pastLimits[1].Desc.debugName = "Test.PastMostLayers";
    pastLimits[2].Desc.depth += 1;
    pastLimits[2].Desc.debugName = "Test.PastDeepest3D";
    pastLimits[3].Desc.width += 1;
    pastLimits[3].Desc.debugName = "Test.PastWidest3D";
    pastLimits[4].Desc.width += 1;
    pastLimits[4].Desc.debugName = "Test.PastWidestVolumeOfDepth1";

    std::vector<std::string> errors;
    {
        TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
        for (const TextureDesc& atLimit : {wide, layered, deep, wide3D, wideVolume})
        {
            const TextureHandle texture = device.CreateTexture(atLimit);
            EXPECT_TRUE(texture.IsValid()) << atLimit.debugName;
            if (texture.IsValid())
                device.DestroyTexture(texture);
        }
        for (const TexturePastALimit& pastLimit : pastLimits)
        {
            const TextureHandle texture = device.CreateTexture(pastLimit.Desc);
            EXPECT_FALSE(texture.IsValid()) << pastLimit.Desc.debugName;
            if (texture.IsValid())
                device.DestroyTexture(texture);
        }
    } // The capture flushes the log when it ends.

    for (const TextureDesc& atLimit : {wide, layered, deep, wide3D, wideVolume})
        EXPECT_EQ(TestLog::CountLinesContaining(errors, "'" + std::string(atLimit.debugName) + "'"), 0u)
            << atLimit.debugName << " at its limit logged an error";
    for (const TexturePastALimit& pastLimit : pastLimits)
    {
        const std::string name = "'" + std::string(pastLimit.Desc.debugName) + "'";
        EXPECT_EQ(TestLog::CountLinesContaining(errors, name), 1u) << name;
        const std::string line = TestLog::FirstLineContaining(errors, name);
        EXPECT_NE(line.find("asks for " + pastLimit.AskedSize), std::string::npos) << line;
        EXPECT_NE(line.find("over this device's " + pastLimit.Limit), std::string::npos) << line;
        const std::string field = pastLimit.Limit.substr(0, pastLimit.Limit.find(' '));
        EXPECT_NE(line.find("Size it from RenderingDeviceCapabilities::" + field), std::string::npos) << line;
    }
}

} // namespace GameEngine::Rendering::Tests
