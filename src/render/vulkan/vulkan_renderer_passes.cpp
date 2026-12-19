#include "render/vulkan/vulkan_renderer.h"
#include "render/gpu/gpu_depth_range.h"
#include "render/gpu/tone_map_uniforms.h"
#include "render/vulkan/descriptor_helpers.h"
#include "render/vulkan/render_pass.h"
#include "render/vulkan/vulkan_renderer_parts.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace {
    /*
    * triangle.vert reads its push constants (a capture's view-projection and clip plane) only in the captures
    * (PROBE_CAPTURE_VERTEX_CONSTANT), but Vulkan wants push constants a shader names set before it draws. The depth
    * prepass and the main pass have none of their own, so they push a blank view, which the shader then ignores.
    * Before, some earlier pass on a compatible layout (the light probes', a shadow tile's) had always pushed one, so the
    * validation layers said nothing until a frame ran without them.
    */
    void pushUnusedView(VkCommandBuffer commands, VkPipelineLayout layout) {
        const GpuCaptureView unused = packCaptureView(Mat4::identity(), noClipPlane());
        vkCmdPushConstants(commands, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(unused), &unused);
    }
}

/*
* The camera's depth alone: the same draws as the main pass, with the main pass's vertex shader and no fragment shader,
* so the depth image ends up holding the nearest surface at every pixel, computed exactly as the main pass computes it.
* The depth image starts cleared (its old contents discarded) and is stored for the main pass. The solid mask starts
* cleared to 1 (solid) and the cut-outs, drawn last, write 0 where they are nearest (contact shadows pass over them).
* The late mesh cluster list's prepass (late) adds its depth to both, kept from the early one's, and draws nothing else.
*/
void VulkanRenderer::drawDepthPrepass(FrameContext& frame, const PassDraws& mainDraws, VkDescriptorSet sceneSet, bool late) {
    const VkCommandBuffer commands = frame.commands;
    const ImageContents contents = late ? ImageContents::Keep : ImageContents::Discard;
    const VkAttachmentLoadOp load = late ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
    depth.transition(commands, ImageState::DepthTarget, contents);
    solidMask.transition(commands, ImageState::ColourTarget, contents);

    const DepthAttachment depthTarget{depth.getView(), load, VK_ATTACHMENT_STORE_OP_STORE, gpuFarDepth};
    const ColourAttachment solidTarget{solidMask.getView(), load, {1.0f, 1.0f, 1.0f, 1.0f}};
    beginRendering(commands, {sceneSize.width, sceneSize.height}, &solidTarget, &depthTarget);
    renderingOpen = true;

    bindScene(commands, *sceneLayout, bindlessTextures->getSet(), sceneSet);
    pushUnusedView(commands, sceneLayout->getPipelineLayout());
    BatchPipelines pipelines{depthPrepassPipeline->get(), depthPrepassCutOutPipeline->get(), VK_CULL_MODE_BACK_BIT};

    if (depthPrepassMeshPipeline) {
        pipelines.meshPlain = depthPrepassMeshPipeline->get();
        pipelines.meshCutOut = depthPrepassCutOutMeshPipeline->get();
        pipelines.meshLayout = sceneLayout->getPipelineLayout();
    }

    stats.drawCalls += drawPassDraws(commands, mainDraws, pipelines);

    if (!late) {
        stats.drawCalls += drawPlacedDraws(commands, {depthPrepassPipeline->get(), depthPrepassCutOutPipeline->get(), VK_CULL_MODE_BACK_BIT}, 0u);
    }

    vkCmdEndRendering(commands);
    renderingOpen = false;
}

/*
* The camera's view into the scene image: one instanced draw per mesh, every object's matrices, material, textures and
* lights read from the scene's buffers. The scene image starts cleared, its old contents discarded (the barrier still
* waits for last frame's reads of it to finish first) to the sky's background colour, which stays wherever nothing is
* drawn. The depth image starts cleared too, or after the depth prepass
* keeps the prepass's depths: the barrier between them (depth target to depth target) makes the prepass's writes
* visible to this pass's depth tests. Its depths are stored only when keepDepth (they are measured afterwards).
* Afterwards the scene image becomes readable for bloom and tone mapping.
*/
void VulkanRenderer::drawMainPass(FrameContext& frame, const PassDraws& mainDraws, VkDescriptorSet sceneSet, bool afterPrepass,
                                  bool keepDepth, bool sampleProbes, bool reflectionSurfaces, VkDescriptorSet glassRaySet, const Vec3& background,
                                  const GpuRayDebugView* sky, const StarrySky* stars) {
    const VkCommandBuffer commands = frame.commands;
    sceneColour.transition(commands, ImageState::ColourTarget, ImageContents::Discard);
    depth.transition(commands, ImageState::DepthTarget, afterPrepass ? ImageContents::Keep : ImageContents::Discard);
    VulkanImage& velocity = taa->getVelocity();
    velocity.transition(commands, ImageState::ColourTarget, ImageContents::Discard);

    // The scene image first, then the velocity image (cleared to no motion: the sky's and every still surface's is the
    // camera's, from depth), then the reflection surfaces when they are written.
    const float none = static_cast<float>(TAA_NO_MOTION);
    std::vector<ColourAttachment> colours{
        ColourAttachment{sceneColour.getView(), VK_ATTACHMENT_LOAD_OP_CLEAR, {background.x, background.y, background.z, 1.0f}},
        ColourAttachment{velocity.getView(), VK_ATTACHMENT_LOAD_OP_CLEAR, {none, none, 0.0f, 0.0f}}};

    if (reflectionSurfaces) {
        const std::array<ColourAttachment, 3> surfaces = reflections->beginSurfaces(commands);
        colours.insert(colours.end(), surfaces.begin(), surfaces.end());
    }

    // The sky drawn in a pass of its own afterwards (its pipelines draw into the scene image alone) tests the depths, so
    // they are kept for it.
    const bool skyAfter = sky != nullptr;
    const VkAttachmentLoadOp depthLoad = afterPrepass ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
    const VkAttachmentStoreOp depthStore = keepDepth || skyAfter ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
    const DepthAttachment depthTarget{depth.getView(), depthLoad, depthStore, gpuFarDepth};
    beginRendering(commands, {sceneSize.width, sceneSize.height}, colours, &depthTarget);
    renderingOpen = true;

    // After the prepass a cut-out's holes have no depth to match, so the plain pipeline draws it too.
    // With glass rays, the ray tracing set goes beside the scene's two.
    const bool glassRays = glassRaySet != VK_NULL_HANDLE;
    const VulkanPipeline& pipeline = *mainPipelines[mainPipelineIndex(afterPrepass, sampleProbes, reflectionSurfaces, false, glassRays)];
    const VulkanPipeline& cutOutPipeline = *mainPipelines[mainPipelineIndex(afterPrepass, sampleProbes, reflectionSurfaces, true, glassRays)];

    if (glassRays) {
        const std::array<VkDescriptorSet, 3> sets{bindlessTextures->getSet(), sceneSet, glassRaySet};
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, sceneRaysLayout.get(), 0, static_cast<std::uint32_t>(sets.size()), sets.data(),
                                0, nullptr);
    } else {
        bindScene(commands, *sceneLayout, bindlessTextures->getSet(), sceneSet);
    }
    pushUnusedView(commands, pipeline.getLayout());
    BatchPipelines pipelines{pipeline.get(), cutOutPipeline.get(), VK_CULL_MODE_BACK_BIT, true};
    const std::size_t cutOutIndex = mainPipelineIndex(afterPrepass, sampleProbes, reflectionSurfaces, true, glassRays);

    if (mainMeshPipelines[cutOutIndex]) {
        pipelines.meshPlain = mainMeshPipelines[mainPipelineIndex(afterPrepass, sampleProbes, reflectionSurfaces, false, glassRays)]->get();
        pipelines.meshCutOut = mainMeshPipelines[cutOutIndex]->get();
        pipelines.meshLayout = pipeline.getLayout();
    }

    stats.drawCalls += drawPassDraws(commands, mainDraws, pipelines);
    stats.drawCalls += drawPlacedDraws(commands, {pipeline.get(), cutOutPipeline.get(), VK_CULL_MODE_BACK_BIT, true}, 0u);

    /*
    * The sky's and the stars' pipelines draw into the scene image alone, so they need a pass of their own: the barriers
    * between make the main pass's colour and depth writes visible to it, which keeps both, and the depth stored only when
    * it is read later.
    */
    if (skyAfter) {
        vkCmdEndRendering(commands);
        sceneColour.transition(commands, ImageState::ColourTarget);
        depth.transition(commands, ImageState::DepthTarget);

        const ColourAttachment kept{sceneColour.getView(), VK_ATTACHMENT_LOAD_OP_LOAD, {}};
        const VkAttachmentStoreOp skyDepthStore = keepDepth ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
        const DepthAttachment keptDepth{depth.getView(), VK_ATTACHMENT_LOAD_OP_LOAD, skyDepthStore, gpuFarDepth};
        beginRendering(commands, {sceneSize.width, sceneSize.height}, &kept, &keptDepth);
    }

    if (sky != nullptr) {
        const VkDescriptorBufferInfo air = frames[frame.frameIndex].scene->atmosphere.describe();
        atmosphere->drawSky(commands, frame.descriptors, air, *sky);

        if (stars != nullptr) {
            starPass->draw(commands, frame.descriptors, frame.frameIndex, *stars, air, atmosphere->sampledTransmittance(), *sky);
        }
    }

    vkCmdEndRendering(commands);
    renderingOpen = false;
    sceneColour.transition(commands, ImageState::SurfaceRead);
}

/*
* The light probes' debug balls, over the finished main pass: the scene image and its depth are drawn into again, both
* kept (the balls are tested against the depth, and write their own), then the image goes back to being read.
*/
void VulkanRenderer::drawProbeBalls(FrameContext& frame, VkDescriptorSet sceneSet, int cascade) {
    const VkCommandBuffer commands = frame.commands;
    sceneColour.transition(commands, ImageState::ColourTarget);
    depth.transition(commands, ImageState::DepthTarget);

    const ColourAttachment colour{sceneColour.getView(), VK_ATTACHMENT_LOAD_OP_LOAD, {}};
    const DepthAttachment depthTarget{depth.getView(), VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE, gpuFarDepth};
    beginRendering(commands, {sceneSize.width, sceneSize.height}, &colour, &depthTarget);
    renderingOpen = true;

    ddgi->drawProbes(commands, frame.descriptors, bindlessTextures->getSet(), sceneSet, cascade);

    vkCmdEndRendering(commands);
    renderingOpen = false;
    sceneColour.transition(commands, ImageState::SurfaceRead);
}

/*
* The ray tracing debug view, over the lit scene: the scene image becomes a colour target again (the main pass's picture
* discarded, since every pixel is drawn), the full-screen triangle traces one ray per pixel (ray_debug.frag), and the
* image goes back to being read for bloom and tone mapping. The frame's top-level structure was built earlier this frame,
* and its barrier made it readable here.
*/
void VulkanRenderer::drawRayDebugView(FrameContext& frame, VkDescriptorSet sceneSet, const Camera& camera, RayDebugView view) {
    const VkCommandBuffer commands = frame.commands;
    sceneColour.transition(commands, ImageState::ColourTarget, ImageContents::Discard);

    const ColourAttachment colour{sceneColour.getView(), VK_ATTACHMENT_LOAD_OP_DONT_CARE, {}};
    beginRendering(commands, {sceneSize.width, sceneSize.height}, &colour, nullptr);
    renderingOpen = true;

    vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, rayDebugPipeline->get());
    const std::array<VkDescriptorSet, 3> sets{bindlessTextures->getSet(), sceneSet, rayTracing->getSceneSet(frame.frameIndex)};
    vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, rayDebugLayout.get(), 0, static_cast<std::uint32_t>(sets.size()),
                            sets.data(), 0, nullptr);

    const GpuRayDebugView rays = packRayDebugView(camera, view, sceneSize.width, sceneSize.height);
    vkCmdPushConstants(commands, rayDebugLayout.get(), VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(rays), &rays);
    drawFullScreenTriangle(commands);

    vkCmdEndRendering(commands);
    renderingOpen = false;
    sceneColour.transition(commands, ImageState::SurfaceRead);
}

/*
* The beacons added to the picture in a block of their own, its depth tested and kept; the picture left readable after,
* as the main pass leaves it.
*/
void VulkanRenderer::drawBeacons(FrameContext& frame, std::span<const PlacedBeacon> beacons, VkDescriptorSet sceneSet) {
    const VkCommandBuffer commands = frame.commands;
    sceneColour.transition(commands, ImageState::ColourTarget);
    depth.transition(commands, ImageState::DepthTarget);

    const ColourAttachment colour{sceneColour.getView(), VK_ATTACHMENT_LOAD_OP_LOAD, {}};
    const DepthAttachment depthTest{depth.getView(), VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE, gpuFarDepth};
    beginRendering(commands, {sceneSize.width, sceneSize.height}, &colour, &depthTest);
    renderingOpen = true;
    beaconPass->draw(commands, frame.descriptors, frame.frameIndex, beacons, cameraOrigin, bindlessTextures->getSet(), sceneSet);
    ++stats.drawCalls;
    vkCmdEndRendering(commands);
    renderingOpen = false;
    sceneColour.transition(commands, ImageState::SurfaceRead);
}

/*
* Glass and blended surfaces, far to near, into the scene image over the opaque picture, its depth tested and not
* written. Set 2 holds the reflection probe's light and the picture before the glass (VulkanOpaquePicture, kept just
* before: refracting glass reads it).
*/
void VulkanRenderer::drawTransparent(FrameContext& frame, const SortedTransparentDraws& transparent, VkDescriptorSet sceneSet, bool sampleProbes,
                                     bool readsProbe, const TransparentRefraction& refraction) {
    const VkCommandBuffer commands = frame.commands;

    // The probe's light becomes readable by fragment shaders, and the picture and its depth (tested, not written; stored,
    // as anti-aliasing reads it) targets again, after the reflections and the depth measurement read them.
    const SampledImage probeLight = reflectionProbe->fragmentReadableLight(commands);
    sceneColour.transition(commands, ImageState::ColourTarget);
    depth.transition(commands, ImageState::DepthTarget);

    const ColourAttachment colour{sceneColour.getView(), VK_ATTACHMENT_LOAD_OP_LOAD, {}};
    const DepthAttachment depthTest{depth.getView(), VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE, gpuFarDepth};
    beginRendering(commands, {sceneSize.width, sceneSize.height}, &colour, &depthTest);
    renderingOpen = true;

    const VkDescriptorSet probeSet = frame.descriptors.allocate(transparentSetLayout.get());
    const std::array<SampledImage, 2> glassImages{probeLight, opaquePicture->sampled()};
    writeSampledImages(device.getDevice(), probeSet, 0, glassImages);

    vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, transparentPipelines[sampleProbes ? 1 : 0]->get());
    const std::array<VkDescriptorSet, 3> sets{bindlessTextures->getSet(), sceneSet, probeSet};
    vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, transparentLayout.get(), 0, static_cast<std::uint32_t>(sets.size()), sets.data(),
                            0, nullptr);
    const GpuTransparentView view = packTransparentView(readsProbe, reflectionProbe->getLevels(), refraction);
    vkCmdPushConstants(commands, transparentLayout.get(), VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, transparentViewOffset,
                       sizeof(view), &view);

    // One object at a time, far to near: a double-sided one's back faces (front faces culled), then its front faces.
    for (const TransparentBatch& batch : transparent.batches) {
        vkCmdSetCullMode(commands, batch.backFaces ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_BACK_BIT);
        const MeshPlacement& placed = bindMesh(commands, batch.mesh);
        vkCmdDrawIndexed(commands, placed.indexCount, 1, placed.firstIndex, static_cast<std::int32_t>(placed.firstVertex), batch.firstInstance);
        ++stats.drawCalls;
    }

    // Left readable, as the main pass leaves it, for whatever reads the picture next.
    vkCmdEndRendering(commands);
    renderingOpen = false;
    sceneColour.transition(commands, ImageState::SurfaceRead);
}

/*
* The reflection probe's capture: this frame's faces (step), each drawn into its own layer of the capture (cleared to
* the background), with the capture's pipeline and that face's view-projection as push constants, then the sky over its
* background, as the main pass draws it. The faces are separate images to the GPU, so they need no barriers between
* them, and faces drawn in earlier frames of the cycle are kept. Everything is drawn from the cycle's origin: the vertex
* shader measures from the camera, so each face's view is moved by the camera's offset from it. The probe's own passes
* follow the cycle's last face (finishCapture).
*/
void VulkanRenderer::drawProbeCapture(FrameContext& frame, const ProbeCaptureStep& step, std::span<const PassDraws> captureDraws,
                                      VkDescriptorSet sceneSet, bool sampleProbes, bool traceRays, float farPlane, const Vec3& background, bool sky) {
    const VkCommandBuffer commands = frame.commands;
    const std::uint32_t size = reflectionProbe->getSize();
    const VulkanPipeline& pipeline = *capturePipelines[capturePipelineIndex(sampleProbes, false, traceRays)];
    const BatchPipelines capturing{pipeline.get(), capturePipelines[capturePipelineIndex(sampleProbes, true, traceRays)]->get(), VK_CULL_MODE_FRONT_BIT};
    const VkPipelineLayout layout = pipeline.getLayout();
    reflectionProbe->beginCapture(commands, step.startsCycle);
    const Vec3 offset = cameraOrigin - probeCycleOrigin;
    const Mat4 fromCamera = Mat4::translation(offset.x, offset.y, offset.z);

    for (int face = step.firstFace; face < step.firstFace + step.faceCount; ++face) {
        const ColourAttachment colour = reflectionProbe->faceColour(face, background);
        const DepthAttachment faceDepth = reflectionProbe->faceDepth(face);
        beginRendering(commands, {size, size}, &colour, &faceDepth);
        renderingOpen = true;

        bindCaptureScene(frame, layout, sceneSet, traceRays);
        const GpuCaptureView view = packCaptureView(cubeFaceViewProjection(face, static_cast<float>(PROBE_NEAR), farPlane) * fromCamera, noClipPlane(), Vec3{}, probeThinning);
        vkCmdPushConstants(commands, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(view), &view);
        stats.drawCalls += drawPassDraws(commands, captureDraws[static_cast<std::size_t>(face)], capturing);
        stats.drawCalls += drawPlacedDraws(commands, capturing, placedViewNumbers.faces.at(static_cast<std::size_t>(face)));

        if (sky) {
            atmosphere->drawSky(commands, frame.descriptors, frames[frame.frameIndex].scene->atmosphere.describe(),
                                packCubeFaceRays(face, probeCycleOrigin, size));
        }

        vkCmdEndRendering(commands);
        renderingOpen = false;
    }

    if (step.finishesCycle) {
        reflectionProbe->finishCapture(commands, frame.descriptors, static_cast<float>(PROBE_NEAR), farPlane, probeCycleOrigin);
    }
}

void VulkanRenderer::bindCaptureScene(FrameContext& frame, VkPipelineLayout layout, VkDescriptorSet sceneSet, bool traceRays) {
    if (traceRays) {
        const std::array<VkDescriptorSet, 3> sets{bindlessTextures->getSet(), sceneSet, rayTracing->getSceneSet(frame.frameIndex)};
        vkCmdBindDescriptorSets(frame.commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, static_cast<std::uint32_t>(sets.size()), sets.data(), 0, nullptr);
    } else {
        bindScene(frame.commands, *sceneLayout, bindlessTextures->getSet(), sceneSet);
    }
}

/*
* A flat mirror's picture: the capture's pipelines (a mirrored view turns triangles round just as a cube face does), the
* scene's draws in the mirror's own view, the sky over the background through the camera's rays mirrored, then the
* picture's blurrier levels (finishDraw).
*/
void VulkanRenderer::drawPlanarReflection(FrameContext& frame, const PassDraws& draws, VkDescriptorSet sceneSet, bool sampleProbes, bool traceRays,
                                          const Mat4& viewProjection, const Vec4& clipPlane, const Vec3& eye, const GpuRayDebugView& skyRays,
                                          const Vec3& background, bool sky) {
    const VkCommandBuffer commands = frame.commands;
    const VulkanPipeline& pipeline = *capturePipelines[capturePipelineIndex(sampleProbes, false, traceRays)];
    const BatchPipelines capturing{pipeline.get(), capturePipelines[capturePipelineIndex(sampleProbes, true, traceRays)]->get(), VK_CULL_MODE_FRONT_BIT};
    const VkPipelineLayout layout = pipeline.getLayout();
    const RenderSize size = planarReflection->getSize();

    planarReflection->beginDraw(commands);
    const ColourAttachment colour = planarReflection->colourTarget(background);
    const DepthAttachment depthTarget = planarReflection->depthTarget();
    beginRendering(commands, {size.width, size.height}, &colour, &depthTarget);
    renderingOpen = true;
    bindCaptureScene(frame, layout, sceneSet, traceRays);
    const GpuCaptureView view = packCaptureView(viewProjection, clipPlane, eye, mirrorThinning);
    vkCmdPushConstants(commands, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(view), &view);
    stats.drawCalls += drawPassDraws(commands, draws, capturing);

    if (sky) {
        atmosphere->drawSky(commands, frame.descriptors, frames[frame.frameIndex].scene->atmosphere.describe(), skyRays);
    }

    vkCmdEndRendering(commands);
    renderingOpen = false;
    planarReflection->finishDraw(commands, frame.descriptors);
}

/*
* The tone mapping pass, into the open pass: the full-screen triangle reads the finished scene texel for texel (between
* texels, filtered, for chromatic aberration) and mixes in the bloom (half the screen's size, filtered). Without bloom the
* shader never reads it, but the slot still needs an image, so the scene stands in. The camera's finish takes the frame's
* field of view (vignetting) and number (film grain).
*/
void VulkanRenderer::drawToneMap(FrameContext& frame, const VulkanPipeline& pipeline, const RenderSettings& settings, const Camera& camera,
                                 const BloomComposite& bloomMix) {
    const VkCommandBuffer commands = frame.commands;
    const CameraView view{camera.getVerticalFov(), camera.getAspectRatio(), static_cast<std::uint32_t>(taaFrame % cameraFrameCycle)};
    const ToneMapUniformData toneMapping = packToneMapping(settings.toneMapping, displayOutput, bloomMix, settings.camera, view);

    vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline.get());
    frame.uniforms.push(VK_SHADER_STAGE_FRAGMENT_BIT, 0, &toneMapping, sizeof(toneMapping));
    frame.uniforms.bind(commands, pipeline);

    const VulkanImage* bloomResult = bloom->getResult();
    const std::array<SampledImage, 2> images{
        SampledImage{shownScene->getView(), linearSampler.get(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        SampledImage{bloomResult != nullptr ? bloomResult->getView() : shownScene->getView(), linearSampler.get(),
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
    };
    const std::array<VkDescriptorBufferInfo, 1> buffers{eyeAdaptation->describeAdaptation()};
    bindFragmentResources(commands, frame.descriptors, pipeline, images, buffers);
    drawFullScreenTriangle(commands);
}
