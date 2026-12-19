#include "render/vulkan/vulkan_renderer.h"
#include "render/gpu/taa.h"
#include "render/vulkan/render_pass.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <vector>

namespace {
    // Golden captures write what the screen would get: 8-bit sRGB (as the SDR swapchain) or scRGB half floats.
    VkFormat captureFormat(bool hdr) {
        return hdr ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_SRGB;
    }

    RawImage readImage(const VulkanBuffer& buffer, VkDeviceSize offset, std::uint32_t width, std::uint32_t height, PixelFormat format) {
        RawImage image;
        image.width = width;
        image.height = height;
        image.format = format;
        image.bytes.resize(static_cast<std::size_t>(width) * height * bytesPerPixel(format));
        std::memcpy(image.bytes.data(), static_cast<const std::byte*>(buffer.getMapped()) + offset, image.bytes.size());
        return image;
    }
}

/*
* The same frame drawn off screen at a fixed size for a fixed display, and read back: the scene image as the main pass
* left it and the tone mapped image as the screen would get it. The images are copied into read-back memory, and a
* final barrier makes the copies visible to the CPU once the fence says they are done. Nothing is presented; the
* display output is restored afterwards. Debug lines and the UI are not drawn. Slow (it waits): for golden images.
*/
CapturedFrame VulkanRenderer::capture(const FrameDescription& description, const RenderSettings& settings, Uint32 width, Uint32 height,
                                      const DisplayOutput& output, int probeWarmUpFrames) {
    const DisplayOutput screenOutput = displayOutput;
    const PixelFormat finalFormat = output.hdr ? PixelFormat::RgbaHalf : PixelFormat::Rgba8;
    const VkDeviceSize sceneBytes = VkDeviceSize{width} * height * bytesPerPixel(PixelFormat::RgbaHalf);
    const VkDeviceSize finalBytes = VkDeviceSize{width} * height * bytesPerPixel(finalFormat);

    ImageDescription targetDescription;
    targetDescription.format = captureFormat(output.hdr);
    targetDescription.width = width;
    targetDescription.height = height;
    targetDescription.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    targetDescription.name = "Golden capture";
    VulkanImage target{device, targetDescription};

    const std::unique_ptr<VulkanPipeline> capturePipeline = createToneMapPipeline(targetDescription.format);
    VulkanBuffer readback{device.getAllocator(), sceneBytes + finalBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, BufferMemory::Readback};

    ensureFrameTextures(width, height, settings);

    // Temporal anti-aliasing settles over two jitter cycles; the capture starts it afresh, from the first point of the
    // cycle, so it repeats exactly.
    const int framesBefore = std::max(tracesProbes(description, settings) ? probeWarmUpFrames : (settings.shadows.fitCascadesToDepth ? 1 : 0),
                                      temporalAntiAliasing(settings.upscaling) ? taaSettleFrames : 0);
    taa->forgetHistory();
    ambientOcclusion->forgetHistory();
    fsrHistory = false;
    dlssHistory = false;
    previousCamera.known = false;
    taaFrame = 0;

    // The frame's probe events happen on the first frame drawn, not on every repeat of it.
    FrameDescription repeated = description;
    repeated.lighting.probeEvents.clear();

    // Every frame a capture draws snaps the eye to its target, so the picture does not depend on what came before.
    capturing = true;

    bakeSkyVisibility(description, settings, true);

    if (framesBefore > 0) {
        drawFramesBeforeCapture(description, repeated, settings, framesBefore);
    }

    const FrameDescription& lastFrame = framesBefore > 0 ? repeated : description;

    FrameContext frame = beginFrame();
    displayOutput = output;

    try {
        const BloomComposite bloomMix = drawScene(frame, lastFrame, settings, nullptr);

        target.transition(frame.commands, ImageState::ColourTarget, ImageContents::Discard);
        const ColourAttachment colour{target.getView(), VK_ATTACHMENT_LOAD_OP_DONT_CARE, {}};
        beginRendering(frame.commands, {width, height}, &colour, nullptr);
        renderingOpen = true;
        beginGpuPass(frame, GpuPass::ToneMap);
        drawToneMap(frame, *capturePipeline, settings, lastFrame.camera, bloomMix);
        endGpuPass(frame, GpuPass::ToneMap);
        vkCmdEndRendering(frame.commands);
        renderingOpen = false;
        finishGpuTimings(frame);

        finishedScene->transition(frame.commands, ImageState::TransferSource);
        target.transition(frame.commands, ImageState::TransferSource);

        VkBufferImageCopy copy{};
        copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        copy.imageSubresource.layerCount = 1;
        copy.imageExtent = {width, height, 1};
        vkCmdCopyImageToBuffer(frame.commands, finishedScene->get(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.get(), 1, &copy);

        copy.bufferOffset = sceneBytes;
        vkCmdCopyImageToBuffer(frame.commands, target.get(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.get(), 1, &copy);

        VkMemoryBarrier2 toHost{};
        toHost.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
        toHost.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        toHost.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        toHost.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
        toHost.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;

        VkDependencyInfo dependency{};
        dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dependency.memoryBarrierCount = 1;
        dependency.pMemoryBarriers = &toHost;
        vkCmdPipelineBarrier2(frame.commands, &dependency);

        submitFrame(frame, false);
        device.waitIdle();
        readback.invalidate();
    }
    catch (...) {
        shadowMemory.forgetAll();
        abandonFrame();
        device.waitIdle();
        displayOutput = screenOutput;
        capturing = false;
        throw;
    }

    displayOutput = screenOutput;
    capturing = false;

    CapturedFrame captured;
    captured.scene = readImage(readback, 0, width, height, PixelFormat::RgbaHalf);
    captured.final = readImage(readback, sceneBytes, width, height, finalFormat);
    return captured;
}

/*
* A golden image is a single frame from cold, so no earlier frame has measured the screen's depths for the sun's cascades
* to be fitted to, and light probes have taken in a single frame's rays, with no light bounced more than once. This draws
* the same frame first, as the frames before it would have: once for the depths, or as many frames as the probes are
* given to gather their light (a still scene, so they settle as in play). It waits for the last and takes its
* measurement, so the capture shows the cascades and probes as play does. Everything else those frames leave behind is
* undone, so the capture is otherwise still a first frame: the light history (a warm one changed which lamps held shadows
* in the lamp field), the atlas layout and the shadow cache. Every frame is the same commands from the same start, so
* the capture comes out the same each time.
*/
void VulkanRenderer::drawFramesBeforeCapture(const FrameDescription& description, const FrameDescription& repeated, const RenderSettings& settings,
                                             int frames) {
    const LightHistory coldHistory = lightHistory;
    const std::vector<Entity> coldContactLights = contactLightHistory;
    const ShadowAtlasLayout coldLayout = shadowLayout;
    std::uint32_t lastFrame = 0;

    for (int drawn = 0; drawn < frames; ++drawn) {
        FrameContext frame = beginFrame();
        lastFrame = frame.frameIndex;

        try {
            drawScene(frame, drawn == 0 ? description : repeated, settings, nullptr);
            finishGpuTimings(frame);
            submitFrame(frame, false);
        }
        catch (...) {
            shadowMemory.forgetAll();
            abandonFrame();
            device.waitIdle();
            throw;
        }
    }

    device.waitIdle();
    lightHistory = coldHistory;
    contactLightHistory = coldContactLights;
    shadowLayout = coldLayout;
    shadowMemory.forgetAll();

    if (const std::optional<ScreenDepthRange> measured = depthRange->collect(lastFrame)) {
        unusedDepthRange = measured;
    }

    if (const std::optional<ScreenDepthRange> measured = mirrorDepthRange->collect(lastFrame)) {
        unusedMirrorDepthRange = measured;
    }
}
