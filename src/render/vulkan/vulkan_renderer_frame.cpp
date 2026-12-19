#include "render/vulkan/vulkan_renderer.h"
#include "core/profiler.h"
#include "render/gpu/loading_screen.h"
#include "render/vulkan/render_pass.h"
#include "render/vulkan/vulkan_check.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <vector>

namespace {
    // The loading screen's colours, in linear light: a dark background, light grey text, the bar's track and its fill.
    constexpr std::array<float, 4> loadingBackground{0.010f, 0.012f, 0.016f, 1.0f};
    constexpr std::array<float, 4> loadingText{0.75f, 0.75f, 0.75f, 1.0f};
    constexpr std::array<float, 4> loadingBarTrack{0.04f, 0.045f, 0.05f, 1.0f};
    constexpr std::array<float, 4> loadingBarFill{0.25f, 0.45f, 0.8f, 1.0f};

    // These rectangles of the colour target cleared to colour, kept within it; empty ones left out.
    void clearRectangles(VkCommandBuffer commands, VkExtent2D extent, std::span<const ScreenRect> rects, const std::array<float, 4>& colour) {
        std::vector<VkClearRect> clears;
        clears.reserve(rects.size());

        for (const ScreenRect& rect : rects) {
            const int left = std::clamp(rect.x, 0, static_cast<int>(extent.width));
            const int top = std::clamp(rect.y, 0, static_cast<int>(extent.height));
            const int right = std::clamp(rect.x + rect.width, 0, static_cast<int>(extent.width));
            const int bottom = std::clamp(rect.y + rect.height, 0, static_cast<int>(extent.height));

            if (right > left && bottom > top) {
                clears.push_back(VkClearRect{VkRect2D{{left, top}, {static_cast<std::uint32_t>(right - left), static_cast<std::uint32_t>(bottom - top)}}, 0, 1});
            }
        }

        if (clears.empty()) {
            return;
        }

        VkClearAttachment attachment{};
        attachment.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        attachment.colorAttachment = 0;
        std::copy(colour.begin(), colour.end(), attachment.clearValue.color.float32);
        vkCmdClearAttachments(commands, 1, &attachment, static_cast<std::uint32_t>(clears.size()), clears.data());
    }
}

/*
* Before a frame: rebuild the swapchain if the window was resized, it went out of date, HDR output turned on or off, or
* the present mode changed, and remake the pipelines that draw into it if its format changed. The GPU must be idle
* first, since the old images may still be in use. If the driver refuses an HDR swapchain, HDR is marked unsupported
* (so it is not tried every frame) and the frame goes out in SDR. False, drawing nothing, while minimised.
*/
bool VulkanRenderer::prepareSwapchain() {
    const bool wantHdr = displayOutput.hdr;

    if (swapchain.exists() && !swapchain.needsRebuild() && swapchain.isHdr() == wantHdr && swapchain.getPresentMode() == presentMode &&
        swapchainFramesInFlight == framesInFlight) {
        return true;
    }

    const bool hdrChanged = swapchain.exists() && swapchain.isHdr() != wantHdr;
    device.waitIdle();
    bool built = false;

    try {
        built = swapchain.rebuild(wantHdr, presentMode, framesInFlight);
    }
    catch (const std::runtime_error& error) {
        if (!wantHdr) {
            throw;
        }

        SDL_Log("HDR output unavailable: %s", error.what());
        displayCapabilities.hdrSwapchainSupported = false;
        displayOutput = DisplayOutput{};
        built = swapchain.rebuild(false, presentMode, framesInFlight);
    }

    if (!built) {
        return false;
    }

    swapchainFramesInFlight = framesInFlight;
    createScreenPipelines(swapchain.getFormat());

    if (hdrChanged) {
        if (displayOutput.hdr) {
            SDL_Log("HDR output on: peak %.2f times SDR white, SDR white at %.2f (%.0f nits)",
                    displayOutput.peakBrightness, displayOutput.whiteLevel, displayOutput.whiteLevel * scrgbWhiteNits);
        }
        else {
            SDL_Log("HDR output off");
        }
    }

    return true;
}

/*
* Waits for the GPU to finish the last frame that used this frame's resources, so they can be reused: its command
* buffer, its descriptor sets and its uniform data. The fence is reset only when the next submission is certain.
*/
FrameContext VulkanRenderer::beginFrame() {
    if (recording) {
        throw std::logic_error("Finish the current frame before beginning another");
    }

    Frame& frame = frames[frameIndex];
    const VkFence fence = frame.finished.get();
    vulkanCheck(vkWaitForFences(device.getDevice(), 1, &fence, VK_TRUE, std::numeric_limits<std::uint64_t>::max()),
                "Waiting for the previous frame failed");

    readGpuTimings(frame);
    if (clothStamps) {
        if (const ClothPassTimings cloth = clothStamps->read(frameIndex); cloth.valid || cloth.overflowed) {
            unreportedClothTimings = cloth;
        }
    }

    // The surfaces this frame's last use measured, for fitting the next shadows (kept until used).
    if (const std::optional<ScreenDepthRange> measured = depthRange->collect(frameIndex)) {
        unusedDepthRange = measured;
    }

    if (const std::optional<ScreenDepthRange> measured = mirrorDepthRange->collect(frameIndex)) {
        unusedMirrorDepthRange = measured;
    }

    if (const std::optional<GpuEyeAdaptation> adapted = eyeAdaptation->collect(frameIndex)) {
        lastEyeAdaptation = adapted;
    }

    if (const std::optional<VirtualShadowCounts> pages = virtualShadows->collect(frameIndex)) {
        lastVirtualShadowCounts = pages;
    }

    const std::optional<VulkanCameraCulling::Collected> culled = cameraCulling->collect(frameIndex);

    if (culled) {
        takeCameraCull(*culled, frameIndex);
    }

    // The bones first: a frame's cluster-compare culls again by its trees and poses.
    takeBonePoses(frameIndex);

    if (const std::optional<VulkanMeshClusterCulling::Collected> clusters = meshClusterCulling->collect(frameIndex)) {
        takeMeshClusterCull(*clusters, culled ? &*culled : nullptr, frameIndex);
    }

    // The sun's casters (stage 4c-i): the draws its view took (counted with the camera's culling, just taken) and its
    // clusters.
    if (const std::optional<VulkanMeshClusterCulling::Collected> casters = virtualShadowClusters->collect(frameIndex)) {
        const std::array<std::uint32_t, MESH_CLUSTER_TOTAL_WORDS>& totals = casters->totals[MESH_CLUSTER_EARLY];
        lastVirtualShadowCasters = VirtualShadowCasters{lastCameraCull.virtualShadowDraws, totals[MESH_CLUSTER_TOTAL_TESTED],
                                                        totals[MESH_CLUSTER_TOTAL_KEPT], totals[MESH_CLUSTER_TOTAL_TRIANGLES]};
    }

    // What was drawn into the pages (stage 4c-ii).
    if (const std::optional<VirtualShadowDrawn> drawn = virtualShadows->collectDrawn(frameIndex)) {
        lastVirtualShadowDrawn = drawn;
    }

    clusterCompareBones.reset();
    planting->collect(frameIndex, jobs);
    placedDrawing->collect(frameIndex);
    const std::optional<VulkanTwigDrawing::Collected> twigsCollected = twigDrawing->collect(frameIndex);
    lastTwigTally = twigsCollected ? std::optional<TwigTally>{twigsCollected->tally} : std::nullopt;
    collectClothReadbacks();

    frame.descriptors->reset();
    frame.uniforms->reset();
    frame.indirect->reset();
    vulkanCheck(vkResetCommandPool(device.getDevice(), frame.commandPool.get(), 0), "Frame command pool reset failed");

    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vulkanCheck(vkBeginCommandBuffer(frame.commands, &begin), "Frame command buffer start failed");
    recording = true;

    // Queries must be reset before they are written again; outside any pass, so first.
    if (frame.timestamps) {
        vkCmdResetQueryPool(frame.commands, frame.timestamps.get(), 0, gpuTimestampCount);
    }

    frame.timestampsWritten = 0;
    frame.timestampsComplete = false;

    return FrameContext{frame.commands, *frame.uniforms, *frame.descriptors, frameIndex};
}

/*
* Ends the command buffer and submits it. A frame for the screen waits for its image's acquire semaphore at the colour
* output stage (nothing before that touches the image, so shadows and the main pass start at once) and signals the
* image's render-finished semaphore, which presentation waits for. The fence tells the CPU when it is all done.
*/
void VulkanRenderer::submitFrame(FrameContext& context, bool toScreen) {
    Frame& frame = frames[frameIndex];
    recording = false;
    vulkanCheck(vkEndCommandBuffer(context.commands), "Frame command buffer end failed");
    frame.uniforms->flush();
    frame.indirect->flush();

    VkCommandBufferSubmitInfo commandInfo{};
    commandInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
    commandInfo.commandBuffer = context.commands;

    VkSemaphoreSubmitInfo wait{};
    wait.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
    wait.semaphore = frame.imageAcquired.get();
    wait.stageMask = acquireWaitStage;

    VkSemaphoreSubmitInfo signal{};
    signal.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
    signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;

    VkSubmitInfo2 submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
    submit.commandBufferInfoCount = 1;
    submit.pCommandBufferInfos = &commandInfo;

    if (toScreen) {
        signal.semaphore = swapchain.getRenderFinished(*acquiredImage);
        submit.waitSemaphoreInfoCount = 1;
        submit.pWaitSemaphoreInfos = &wait;
        submit.signalSemaphoreInfoCount = 1;
        submit.pSignalSemaphoreInfos = &signal;
    }

    const VkFence fence = frame.finished.get();
    vulkanCheck(vkResetFences(device.getDevice(), 1, &fence), "Frame fence reset failed");
    vulkanCheck(vkQueueSubmit2(device.getQueue(), 1, &submit, fence), "Frame submission failed");

    if (toScreen) {
        const std::uint32_t image = *acquiredImage;
        acquiredImage.reset();
        swapchain.present(device.getQueue(), image);
    }

    frameIndex = (frameIndex + 1) % framesInFlight;
}

/*
* After an error mid-frame: close what is open, and still submit and present an acquired image (with whatever was drawn),
* since the swapchain lent it and expects it back. Errors here are ignored: the first one is being reported.
*/
void VulkanRenderer::abandonFrame() noexcept {
    if (!recording) {
        return;
    }

    Frame& frame = frames[frameIndex];

    try {
        if (renderingOpen) {
            vkCmdEndRendering(frame.commands);
            renderingOpen = false;
        }

        FrameContext context{frame.commands, *frame.uniforms, *frame.descriptors, frameIndex};
        const bool toScreen = acquiredImage.has_value();

        if (toScreen) {
            transitionImage(frame.commands, swapchain.getImage(*acquiredImage), VK_IMAGE_ASPECT_COLOR_BIT,
                            swapchain.getState(*acquiredImage), ImageState::Present);
        }

        submitFrame(context, toScreen);
    }
    catch (...) {
        recording = false;
        acquiredImage.reset();
    }
}

/*
* Once the frame's fence has passed, the GPU has written every timestamp it was given, so they are read without
* waiting. Only a frame that wrote them all is read (not an abandoned one, or one that found no swapchain image);
* VK_NOT_READY would mean a stamp is missing, and that frame is simply not reported.
*/
void VulkanRenderer::readGpuTimings(Frame& frame) {
    if (!frame.timestamps || !frame.timestampsComplete) {
        return;
    }

    frame.timestampsComplete = false;
    std::array<std::uint64_t, gpuTimestampCount> ticks{};
    const VkResult result = vkGetQueryPoolResults(device.getDevice(), frame.timestamps.get(), 0, gpuTimestampCount, sizeof(ticks), ticks.data(),
                                                  sizeof(std::uint64_t), VK_QUERY_RESULT_64_BIT);

    if (result == VK_NOT_READY) {
        return;
    }

    vulkanCheck(result, "Reading the GPU timestamps failed");
    unreportedGpuTimings = gpuTimingsFromTicks(ticks, device.getTimestampPeriod(), device.getTimestampValidBits());
    unreportedClothTicks = frame.clothTicks;
}

/*
* Writes the frame's timestamps up to and including this one. Each is written once everything recorded before it has
* finished on the GPU (the all-commands stage), so the gap between two is how much later the frame finished because of
* the work between them. Stamps a skipped pass would have written go in at the same moment, so it takes no time.
*/
void VulkanRenderer::writeTimestampsThrough(FrameContext& context, std::uint32_t index) {
    Frame& frame = frames[context.frameIndex];

    if (!frame.timestamps) {
        return;
    }

    while (frame.timestampsWritten <= index && frame.timestampsWritten < gpuTimestampCount) {
        vkCmdWriteTimestamp2(context.commands, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, frame.timestamps.get(), frame.timestampsWritten);
        ++frame.timestampsWritten;
    }
}

// Pass number p starts at stamp p and ends at stamp p + 1, and is labelled in between for RenderDoc and Nsight.
void VulkanRenderer::beginGpuPass(FrameContext& frame, GpuPass pass) {
    writeTimestampsThrough(frame, static_cast<std::uint32_t>(pass));
    device.beginLabel(frame.commands, gpuPassName(pass));
}

void VulkanRenderer::endGpuPass(FrameContext& frame, GpuPass pass) {
    device.endLabel(frame.commands);
    writeTimestampsThrough(frame, static_cast<std::uint32_t>(pass) + 1);
}

// After the last pass: any stamps of passes not drawn are written, and the frame is marked for reading next time round.
void VulkanRenderer::finishGpuTimings(FrameContext& context) {
    writeTimestampsThrough(context, gpuTimestampCount - 1);
    Frame& frame = frames[context.frameIndex];
    frame.timestampsComplete = static_cast<bool>(frame.timestamps);
}

/*
* The window's image cleared to the background as the rendering begins, then the bar and the text as cleared
* rectangles: the one way to draw that needs no pipeline, since none may be built yet.
*/
bool VulkanRenderer::drawLoadingScreen(const LoadingProgress& progress) {
    if (!prepareSwapchain()) {
        SDL_Delay(10);
        return false;
    }

    FrameContext frame = beginFrame();

    try {
        acquiredImage = swapchain.acquire(frames[frameIndex].imageAcquired.get());

        if (!acquiredImage) {
            submitFrame(frame, false);
            return false;
        }

        const VkExtent2D extent = swapchain.getExtent();
        const std::uint32_t image = *acquiredImage;
        ImageState& imageState = swapchain.getState(image);
        transitionImage(frame.commands, swapchain.getImage(image), VK_IMAGE_ASPECT_COLOR_BIT, imageState, ImageState::ColourTarget, ImageContents::Discard);

        const ColourAttachment colour{swapchain.getView(image), VK_ATTACHMENT_LOAD_OP_CLEAR, loadingBackground};
        beginRendering(frame.commands, extent, &colour, nullptr);
        renderingOpen = true;

        const LoadingScreenLayout screen = layoutLoadingScreen(static_cast<int>(extent.width), static_cast<int>(extent.height), progress);
        clearRectangles(frame.commands, extent, std::span<const ScreenRect>{&screen.barBack, 1}, loadingBarTrack);
        clearRectangles(frame.commands, extent, std::span<const ScreenRect>{&screen.barFill, 1}, loadingBarFill);
        clearRectangles(frame.commands, extent, screen.text, loadingText);

        vkCmdEndRendering(frame.commands);
        renderingOpen = false;
        transitionImage(frame.commands, swapchain.getImage(image), VK_IMAGE_ASPECT_COLOR_BIT, imageState, ImageState::Present);
        submitFrame(frame, true);
    }
    catch (...) {
        abandonFrame();
        throw;
    }

    return true;
}

/*
* The whole frame arrives at once, so the renderer decides how to draw it: the shadow views into the atlas, the camera's
* view into the scene image (reading the atlas), bloom, then tone mapping into the swapchain image with the debug lines
* and the UI on top. The image goes from "acquired" to a colour target (its old contents discarded, since every pixel is
* written) and, at the end, to the layout presentation needs.
*/
bool VulkanRenderer::render(const FrameDescription& description, const RenderSettings& settings, ImDrawData* ui) {
    updateDisplayOutput(settings.display);

    if (!prepareSwapchain()) {
        SDL_Delay(10);
        return false;
    }

    cpuClock.start(profilerSeconds());
    bakeSkyVisibility(description, settings, false);
    cpuClock.lap(CpuStage::SkyBake, profilerSeconds());
    FrameContext frame = beginFrame();

    try {
        acquiredImage = swapchain.acquire(frames[frameIndex].imageAcquired.get());
        cpuClock.lap(CpuStage::Wait, profilerSeconds());

        if (!acquiredImage) {
            // Out of date (a resize mid-frame): nothing to draw into. Submit the empty buffer and rebuild next frame.
            submitFrame(frame, false);
            return false;
        }

        const VkExtent2D extent = swapchain.getExtent();
        ensureFrameTextures(extent.width, extent.height, settings);

        const BloomComposite bloomMix = drawScene(frame, description, settings, ui);
        const std::uint32_t image = *acquiredImage;
        ImageState& imageState = swapchain.getState(image);

        transitionImage(frame.commands, swapchain.getImage(image), VK_IMAGE_ASPECT_COLOR_BIT, imageState, ImageState::ColourTarget,
                        ImageContents::Discard);

        const ColourAttachment colour{swapchain.getView(image), VK_ATTACHMENT_LOAD_OP_DONT_CARE, {}};
        beginRendering(frame.commands, extent, &colour, nullptr);
        renderingOpen = true;

        // Labels begin and end inside the one rendering block, so none crosses its boundary.
        beginGpuPass(frame, GpuPass::ToneMap);
        drawToneMap(frame, *toneMapPipeline, settings, description.camera, bloomMix);
        endGpuPass(frame, GpuPass::ToneMap);

        // Last, so they are drawn over the finished image in exactly their own colours, and the UI over them.
        beginGpuPass(frame, GpuPass::DebugLines);
        debugLines->draw(frame, viewProjection, frameWidth, frameHeight);
        endGpuPass(frame, GpuPass::DebugLines);

        if (ui != nullptr) {
            beginGpuPass(frame, GpuPass::Overlay);
            overlay->composite(frame, displayOutput.whiteLevel);
            endGpuPass(frame, GpuPass::Overlay);
        }

        vkCmdEndRendering(frame.commands);
        renderingOpen = false;

        transitionImage(frame.commands, swapchain.getImage(image), VK_IMAGE_ASPECT_COLOR_BIT, imageState, ImageState::Present);
        finishGpuTimings(frame);
        cpuClock.lap(CpuStage::Record, profilerSeconds());
        submitFrame(frame, true);
        cpuClock.lap(CpuStage::Submit, profilerSeconds());
        stats.cpu = cpuClock.finish();
    }
    catch (...) {
        // The shadow pass may have stopped part-way, so no cached tile can be trusted.
        shadowMemory.forgetAll();
        abandonFrame();
        throw;
    }

    return true;
}
