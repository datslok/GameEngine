#include "render/vulkan/vulkan_renderer.h"
#include "render/gpu/compute_dispatch.h"
#include "render/gpu/ddgi_sampling.h"
#include "render/gpu/material_uniforms.h"
#include "render/gpu/parallax.h"
#include "render/vulkan/buffer_barrier.h"
#include "render/vulkan/render_pass.h"
#include "render/vulkan/vulkan_renderer_parts.h"
#include "scene/moon.h"
#include "scene/sky_object.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

/*
* Where the sun's cascades end (cascades.h): moved along its ladder whenever a new measurement of the screen's depths has
* come back, and otherwise left where it was. The depths are turned into distances with this frame's lens, the same as
* the measured frame's unless the near or far plane changed in between. With fitting off, nothing is fitted and stale
* measurements are dropped, so turning it on starts from the full shadow distance. A flat mirror's cascades follow its
* picture's depths the same way: the picture is drawn with the camera's lens, reflected, so its depths turn into
* distances along the mirrored camera's view with the same planes. Its fit stays while no mirror is drawn, ready for the
* next.
*/
void VulkanRenderer::updateSunShadowFit(const ShadowSettings& settings, const Camera& camera) {
    if (!settings.fitCascadesToDepth) {
        sunShadowFit = ShadowDistanceFit{};
        mirrorShadowFit = ShadowDistanceFit{};
        unusedDepthRange.reset();
        unusedMirrorDepthRange.reset();
        return;
    }

    if (const std::optional<ScreenDepthRange> measured = std::exchange(unusedDepthRange, std::nullopt)) {
        sunShadowFit = fitShadowDistance(sunShadowFit, farthestSurfaceDistance(*measured, camera.getNearPlane(), camera.getFarPlane()));
    }

    if (const std::optional<ScreenDepthRange> measured = std::exchange(unusedMirrorDepthRange, std::nullopt)) {
        mirrorShadowFit = fitShadowDistance(mirrorShadowFit, farthestSurfaceDistance(*measured, camera.getNearPlane(), camera.getFarPlane()));
    }
}

bool VulkanRenderer::readsSkyGrid(const FrameDescription& description, const RenderSettings& settings) const {
    return settings.skyVisibility.enabled && description.staticLevel != nullptr && !tracesProbes(description, settings);
}

// The grid follows the camera's place in the world (the main pass measures from it too, cameraOrigin).
void VulkanRenderer::bakeSkyVisibilityAhead(const FrameDescription& description, const RenderSettings& settings) {
    bakeSkyVisibility(description, settings, false);
}

void VulkanRenderer::bakeSkyVisibility(const FrameDescription& description, const RenderSettings& settings, bool everything) {
    validateSkyVisibility(settings.skyVisibility);

    if (readsSkyGrid(description, settings)) {
        skyVisibility->bake(description, description.camera.getPosition(), settings.skyVisibility, jobs, everything);
    }
}

/*
* The frame's GPU scene, into its upload buffers: the frame's uniform block, one instance per draw in the frame (instance
* i is draw i, whichever views draw it) with its material numbered in the frame's material table, the lights with their
* shadows, the shadow tiles, and the draw list: the main pass's instance numbers in batch order (so each batch is a run),
* then the shadow tiles', and with light probes their numbers in the uniform block and the lights their rays' hits may
* need. Returns the scene's set 1, pointing at them and at the shadow atlas, BRDF table and probe atlases, bound once per
* pass.
*/
VkDescriptorSet VulkanRenderer::writeScene(FrameContext& frame, const FrameDescription& description, const GpuLights& lights,
                                           const ShadowPlan& shadows, const DrawListLayout& drawList,
                                           const RenderSettings& settings,
                                           std::span<const ProbeCascade> probes,
                                           const ProbeHitLights& hitLights, std::span<const MirrorPair> mirrorPairs, bool occlusion,
                                           bool occlusionBlurred, bool occlusionAccumulates, bool gathersLight, bool glassShadows, const GpuFog& frameFog,
                                           bool readsSkyVisibility, const ContactShadowFrame& contact) {
    const bool mirrorLight = !mirrorPairs.empty();

    /*
    * The still draws' records come kept from earlier frames (render/gpu/still_instances.h), packed again only where the
    * frame built them; the moving draws' are packed now, their materials in a table over the still one. Textures are
    * checked where something was packed: a kept record's were checked when it was. Then copied into the lasting
    * buffers where they changed (writeLastingRecords).
    */
    const std::vector<DrawRange> repacked = stillInstances.update(description, jobs);
    const SceneRecords records = packMovingDraws(description, stillInstances, jobs);
    const auto checkTextures = [&](std::size_t first, std::size_t count) {
        jobs.parallelFor(count, 256, [&](std::size_t draw) {
            checkTexturesUploaded(description.draws[first + draw].material);
        });
    };

    for (const DrawRange& range : repacked) {
        checkTextures(range.first, range.count);
    }

    checkTextures(description.stillDraws, description.draws.size() - description.stillDraws);

    for (const DrawItem& part : description.plantedParts) {
        checkTexturesUploaded(part.material);
    }

    SceneBuffers& buffers = *frames[frame.frameIndex].scene;
    GpuFrameData frameData = makeFrameData(lights, relativeViewProjection, cameraOrigin, clusterGrid, settings.clusteredShading,
                                           settings.clusterHeatmap, settings.shadows);
    packMeshClusterBuffers(frameMeshClusterBuffers, frameData.meshClusterBuffers);

    for (std::size_t buffer = 0; buffer < frameVirtualShadowBuffers.size(); ++buffer) {
        frameData.virtualShadowBuffers[2 * buffer] = static_cast<std::uint32_t>(frameVirtualShadowBuffers[buffer] & 0xFFFFFFFFu);
        frameData.virtualShadowBuffers[2 * buffer + 1] = static_cast<std::uint32_t>(frameVirtualShadowBuffers[buffer] >> 32);
    }

    if (!probes.empty()) {
        const GlobalIlluminationSettings& illumination = settings.globalIllumination;
        packProbeSampling(frameData, ProbeSampling{countCascadeProbes(probes), static_cast<int>(probes.size()), illumination.selfShadowBias,
                                                   illumination.bounceEnergy, illumination.lightsPerHit, hitLights.points, hitLights.spots});
    }

    frameData.textureOptions[0] = textureLodBias(sceneSize, frameWidth, frameUpscaler);
    frameData.textureOptions[1] = settings.normalMapFiltering ? 1.0f : 0.0f;
    frameData.textureOptions[2] = settings.specularAntiAliasing ? settings.specularAntiAliasingVariance : 0.0f;
    frameData.textureOptions[3] = settings.materials.clearCoat ? 1.0f : 0.0f;
    frameData.materialOptions[0] = settings.materials.parallax ? 1.0f : 0.0f;
    frameData.materialOptions[1] = settings.materials.parallaxSelfShadows ? 1.0f : 0.0f;
    frameData.materialOptions[2] = static_cast<float>(std::clamp(settings.materials.parallaxSteps, parallaxFewestSteps, parallaxMostSteps));
    frameData.materialOptions[3] = settings.materials.lightThroughLeaves ? 1.0f : 0.0f;
    frameData.leafOptions[0] = std::clamp(settings.materials.leafNormalBlend, 0.0f, 1.0f);
    frameData.levelOptions[0] = cameraThinning;
    // The frame, turning the level fades' dither (level_fade.glsl) for temporal anti-aliasing to blend; held without it.
    frameData.levelOptions[1] = temporalAntiAliasing(settings.upscaling) ? static_cast<float>(taaFrame % noiseCycleFrames) : 0.0f;
    frameData.levelOptions[2] = settings.levelOfDetail.impostorSelfShadow ? 1.0f : 0.0f;
    frameData.levelOptions[3] = settings.levelOfDetail.impostorShadowBias;
    // A sun shadow option for cards, in the cascades' spare word (levelOptions is full).
    frameData.cascadeOptions[2] = settings.levelOfDetail.impostorShadowSpread;
    // The main pass's motion vectors, worked out while anti-aliasing is temporal (it alone reads them, with motion blur).
    packFrameMotion(frameData, previousMotionViewProjection, frameJitter, temporalAntiAliasing(settings.upscaling));
    frameData.mirroredLightOptions[0] = mirrorLight ? 1 : 0;
    // The frame, so rough mirrors' footprints are sampled differently each frame for temporal anti-aliasing to average
    // (kept small: the shaders turn it into a float offset of the noise).
    frameData.mirroredLightOptions[1] = static_cast<std::int32_t>(taaFrame % noiseCycleFrames);
    frameData.ambientOcclusionOptions[0] = occlusion ? 1 : 0;
    frameData.ambientOcclusionOptions[1] = settings.ambientOcclusion.multipleBounces && !gathersLight ? 1 : 0;
    frameData.ambientOcclusionOptions[2] = settings.ambientOcclusion.specularOcclusion ? 1 : 0;
    const std::span<const ProbeCascade> skyCascades = readsSkyVisibility ? skyVisibility->getCascades() : std::span<const ProbeCascade>{};
    const GpuSkyVisibilityOptions skyOptions = packSkyVisibilityOptions(settings.skyVisibility, static_cast<int>(skyCascades.size()));
    std::copy(std::begin(skyOptions.values), std::end(skyOptions.values), std::begin(frameData.skyVisibilityOptions));
    frameData.contactShadowOptions[0] = contact.sun ? 1.0f : 0.0f;
    frameData.contactShadowOptions[1] = contact.lights.empty() ? 0.0f : 1.0f;
    const std::array<std::int32_t, CONTACT_MAX_LIGHTS> contactSlots = contactLightSlotCodes(contact.lights);
    std::copy(contactSlots.begin(), contactSlots.end(), std::begin(frameData.contactLightSlots));
    buffers.frameData.write(&frameData, sizeof(frameData));
    buffers.skyLight.write(lights.ambient, sizeof(lights.ambient));
    const GpuAtmosphere packedAtmosphere = description.lighting.atmosphere ? packFrameAtmosphere(description, lights) : GpuAtmosphere{};
    buffers.atmosphere.write(&packedAtmosphere, sizeof(packedAtmosphere));
    buffers.probeHitLights.write(hitLights.lights);
    const GpuMirrorPairs packedPairs = packMirrorPairs(mirrorPairs, settings.mirroredLights);
    buffers.mirrorPairs.write(&packedPairs, sizeof(packedPairs));
    const GpuGlassBounds glassBounds = packGlassBounds(description.draws, glassShadows);
    buffers.glassBounds.write(&glassBounds, sizeof(glassBounds));
    buffers.fog.write(&frameFog, sizeof(frameFog));
    buffers.skyVisibilityCascades.write(packProbeCascades(skyCascades, cameraOrigin));
    writeLastingRecords(frame, repacked, records);
    buffers.directionalLights.write(lights.directional);
    buffers.pointLights.write(lights.points);
    buffers.spotLights.write(lights.spots);
    buffers.shadowTiles.write(shadows.tileData);
    // The CPU's entries only (glass, its shadows); the GPU's regions are written by the culling.
    buffers.drawList.writeRuns(drawList);

    // The terrain's patches (at least one record, so the buffer is never empty).
    std::vector<GpuTerrainPatch> patches(std::max<std::size_t>(description.terrainPatches.size(), 1));
    std::transform(description.terrainPatches.begin(), description.terrainPatches.end(), patches.begin(), packTerrainPatch);
    buffers.terrainPatches.write(patches);
    updateTerrainHeights(description);
    buffers.wind.write(&frameWind, sizeof(frameWind));

    writeLianaShapes(frame, description.lianaShapes);

    // The placed parts' instances in the placed table's order (render/gpu/placed_drawing.h; one unused without).
    std::vector<GpuInstance> placedParts;

    if (framePlaced) {
        for (const std::size_t draw : placedDrawing->getTable(frame.frameIndex).draws) {
            placedParts.push_back(records.planted[draw]);
        }
    }

    // A cluster-compare asked culls the placed plants' parts on the CPU too.
    clusterComparePlacedParts.clear();

    if (clusterCompareAsked) {
        clusterComparePlacedParts = placedParts;
    }

    placedParts.resize(std::max<std::size_t>(placedParts.size(), 1));
    buffers.placedParts.write(placedParts);
    updateVertexRecords(hangingRecords.data(), hangingRecords.size() * sizeof(hangingRecords.front()), hangingChanged, hangingVertices);
    updateVertexRecords(thinningRecords.data(), thinningRecords.size() * sizeof(GpuThinningRecord), thinningChanged, thinningCards);
    updateVertexRecords(swayBindingRecords.data(), swayBindingRecords.size() * sizeof(std::uint32_t), swayBindingsChanged, swayBindings);

    // The occlusion pyramids the mesh shaders' far leaves are tested against (stand-ins without mesh clusters drawn).
    const std::optional<SampledImage> leafPyramidEarly = device.supportsMeshShaders() ? meshClusterCulling->sampledEarlyDepth() : std::nullopt;
    const std::optional<SampledImage> leafPyramidWhole = device.supportsMeshShaders() ? meshClusterCulling->sampledWholeDepth() : std::nullopt;
    const SceneImages images{
        SampledImage{shadowAtlas.getView(), shadowSampler.get(), VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL},
        SampledImage{shadowAtlas.getView(), shadowDepthSampler.get(), VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL},
        sampled(*brdfTable),
        !probes.empty() ? ddgi->sampledIrradiance() : sampled(*noProbesTexture),
        !probes.empty() ? ddgi->sampledDistance() : sampled(*noProbesTexture),
        !probes.empty() ? ddgi->sampledFastIrradiance() : sampled(*noProbesTexture),
        description.lighting.atmosphere ? atmosphere->sampledSkyView() : sampled(*noProbesTexture),
        mirrorLight ? mirroredLights->sampledLight() : sampled(*noProbesTexture),
        mirrorLight ? mirroredLights->sampledDirection() : sampled(*noProbesTexture),
        occlusion ? ambientOcclusion->sampledOcclusion(occlusionBlurred, occlusionAccumulates) : sampled(*noProbesTexture),
        fog->sampledVolume(),
        skyVisibility->sampled(),
        contact.runs() ? contactShadows->sampledShadow() : sampled(*noProbesTexture),
        contact.runs() ? contactShadows->sampledLights() : sampled(*noProbesTexture),
        glassMapSize.width > 0 ? SampledImage{glassShadowTint.getView(), linearSampler.get(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}
                               : sampled(*noProbesTexture),
        glassMapSize.width > 0 ? SampledImage{glassShadowDepth.getView(), nearestSampler.get(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}
                               : sampled(*noProbesTexture),
        wind->sampledSprings(),
        wind->sampledPreviousSprings(),
        leafPyramidEarly.value_or(sampled(*noProbesTexture)),
        leafPyramidWhole.value_or(sampled(*noProbesTexture)),
        frameVirtualShadowBuffers[0] != 0
            ? SampledImage{virtualShadows->getPool()->getView(), nearestSampler.get(),
                           virtualShadows->drawsByAtomics() ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL}
            : sampled(*noProbesTexture),
        virtualShadows->getAtomicPoolView(),
    };

    SceneBufferViews views;
    views.instances = lastingInstances->describe();
    views.materials = lastingMaterials->describe();
    views.previousModels = lastingPreviousModels->describe();
    views.probeStates = !probes.empty() ? ddgi->describeProbeStates(frame.frameIndex) : VkDescriptorBufferInfo{noProbeStates.get(), 0, VK_WHOLE_SIZE};
    views.probeCascades = !probes.empty() ? ddgi->describeProbeCascades(frame.frameIndex) : VkDescriptorBufferInfo{noProbeCascades.get(), 0, VK_WHOLE_SIZE};
    views.skyLight = description.lighting.atmosphere ? atmosphere->describeSkyLight() : buffers.skyLight.describe();
    views.terrainHeights = VkDescriptorBufferInfo{uploadedTerrain != nullptr ? terrainHeights.get() : noTerrainHeights.get(), 0, VK_WHOLE_SIZE};
    views.hangingVertices = VkDescriptorBufferInfo{hangingRecords.empty() ? noHangingVertices.get() : hangingVertices.get(), 0, VK_WHOLE_SIZE};
    views.thinningCards = VkDescriptorBufferInfo{thinningRecords.empty() ? noThinningCards.get() : thinningCards.get(), 0, VK_WHOLE_SIZE};
    views.placedPlants = VkDescriptorBufferInfo{framePlaced ? planting->getPlants() : noPlacedRecords.get(), 0, VK_WHOLE_SIZE};
    views.placedEntries = framePlaced ? placedDrawing->describeEntries(frame.frameIndex) : VkDescriptorBufferInfo{noPlacedRecords.get(), 0, VK_WHOLE_SIZE};
    views.twigEntries = VkDescriptorBufferInfo{frameTwigs ? twigDrawing->getEntries(frame.frameIndex) : noPlacedRecords.get(), 0, VK_WHOLE_SIZE};
    views.twigs = VkDescriptorBufferInfo{frameTwigs ? twigDrawing->getTwigs() : noPlacedRecords.get(), 0, VK_WHOLE_SIZE};
    views.twigBindings = VkDescriptorBufferInfo{frameTwigs ? twigDrawing->getTwigBindings() : noPlacedRecords.get(), 0, VK_WHOLE_SIZE};
    const auto twigView = [&](VkBuffer buffer) { return VkDescriptorBufferInfo{frameTwigs && buffer != VK_NULL_HANDLE ? buffer : noPlacedRecords.get(), 0, VK_WHOLE_SIZE}; };
    views.farClusters = twigView(twigDrawing->getFarClusters());
    views.farLeaves = twigView(twigDrawing->getFarLeaves());
    views.farShapes = twigView(twigDrawing->getFarShapes());
    views.virtualShadowFrame = virtualShadows->frameRecord(frame.frameIndex);
    views.virtualShadowTable = virtualShadows->pageTable();
    views.swayBindings = VkDescriptorBufferInfo{swayBindingRecords.empty() ? noPlacedRecords.get() : swayBindings.get(), 0, VK_WHOLE_SIZE};
    const auto boneView = [&](VkBuffer buffer) { return VkDescriptorBufferInfo{buffer != VK_NULL_HANDLE ? buffer : noPlacedRecords.get(), 0, VK_WHOLE_SIZE}; };
    views.boneTrees = boneView(bonePosing->getTrees());
    views.bonePlantTrees = boneView(bonePosing->getPlantTrees());
    views.bonePoses = boneView(bonePosing->getPoses());
    views.lianaTreePlants = boneView(lianaTrees->getFound());
    views.lianaShapes = lianaShapeRecords->describe();
    return writeSceneSet(frame.descriptors, *sceneLayout, buffers, images, clusterMasks, views);
}

/*
* The instances, last-frame matrices and materials kept in GPU memory brought up to date: the still records the frame
* packed again (repacked; every one when a buffer was made afresh), the still table's new materials, then the moving
* draws' records and their own materials after the still ones', copied every frame (they grow with what moves).
*/
void VulkanRenderer::writeLastingRecords(const FrameContext& frame, const std::vector<DrawRange>& repacked, const SceneRecords& records) {
    const std::span<const GpuInstance> stillRecords = stillInstances.getInstances();
    const std::span<const std::array<float, 16>> stillPrevious = stillInstances.getPreviousModels();
    const std::size_t stillCount = stillRecords.size();
    const std::size_t drawCount = stillCount + records.moving.size();
    const std::vector<DrawRange> everyStill{DrawRange{0, stillCount}};
    const std::vector<DrawRange> movingRange{DrawRange{0, records.moving.size()}};

    std::vector<LastingWrite> instanceWrites;
    appendLastingWrites(instanceWrites, lastingInstances->reserve(drawCount) ? everyStill : repacked, stillRecords, 0);
    appendLastingWrites(instanceWrites, movingRange, std::span<const GpuInstance>{records.moving}, stillCount);
    lastingInstances->write(frame.commands, frame.frameIndex, instanceWrites);

    // A cluster-compare asked for culls these on the CPU too, as the GPU reads them.
    clusterCompareInstances.clear();

    if (clusterCompareAsked) {
        clusterCompareInstances.assign(stillRecords.begin(), stillRecords.end());
        clusterCompareInstances.insert(clusterCompareInstances.end(), records.moving.begin(), records.moving.end());
    }

    std::vector<LastingWrite> previousWrites;
    appendLastingWrites(previousWrites, lastingPreviousModels->reserve(drawCount) ? everyStill : repacked, stillPrevious, 0);
    appendLastingWrites(previousWrites, movingRange, std::span<const std::array<float, 16>>{records.movingPrevious}, stillCount);
    lastingPreviousModels->write(frame.commands, frame.frameIndex, previousWrites);

    const std::vector<GpuMaterial>& stillMaterials = stillInstances.getMaterials().getEntries();
    const std::vector<GpuMaterial>& movingMaterials = records.materials.getEntries();
    const std::size_t firstNew = lastingMaterials->reserve(stillMaterials.size() + movingMaterials.size()) ? 0 : stillInstances.getFirstNewMaterial();
    std::vector<LastingWrite> materialWrites;
    appendLastingWrites(materialWrites, {DrawRange{firstNew, stillMaterials.size() - firstNew}}, std::span<const GpuMaterial>{stillMaterials}, 0);
    appendLastingWrites(materialWrites, {DrawRange{0, movingMaterials.size()}}, std::span<const GpuMaterial>{movingMaterials}, stillMaterials.size());
    lastingMaterials->write(frame.commands, frame.frameIndex, materialWrites);

    lastingCopiedBytes = lastingInstances->getCopiedBytes() + lastingPreviousModels->getCopiedBytes() + lastingMaterials->getCopiedBytes();
}

/*
* A slot's block is replaced whole when its cell changes and shared otherwise, so a block other than the one last
* copied there (or every block, when the buffer was made afresh or the slots' size changed) is all that is copied: the
* cost grows with the cells made, not with the lianas held.
*/
void VulkanRenderer::writeLianaShapes(const FrameContext& frame, const LianaShapes& shapes) {
    const std::size_t perSlot = shapes.perSlot;

    if (lianaShapeRecords->reserve(std::max<std::size_t>(shapes.slots.size() * perSlot, 1)) || perSlot != uploadedLianaPerSlot) {
        uploadedLianaSlots.clear();
        uploadedLianaPerSlot = perSlot;
    }

    uploadedLianaSlots.resize(shapes.slots.size());
    std::vector<LastingWrite> writes;

    for (std::size_t slot = 0; slot < shapes.slots.size(); ++slot) {
        const std::shared_ptr<const std::vector<LianaShape>>& block = shapes.slots[slot];

        if (block && !block->empty() && block != uploadedLianaSlots[slot]) {
            writes.push_back(LastingWrite{slot * perSlot, reinterpret_cast<const std::byte*>(block->data()), std::min(block->size(), perSlot)});
        }

        uploadedLianaSlots[slot] = block;
    }

    lianaShapeRecords->write(frame.commands, frame.frameIndex, writes);
}

/*
* The heights change rarely (a game builds its land once), so they live in GPU memory, copied there through a staging
* buffer when the frame brings other heights or a new version; the frames in flight may still read the old buffer, so
* the GPU is waited for first. Without a terrain the stand-in is bound and the old buffer kept until another comes.
*/
void VulkanRenderer::updateTerrainHeights(const FrameDescription& description) {
    const TerrainHeights* source = description.terrainHeights.get();

    if (source == nullptr || (source == uploadedTerrain && description.terrainHeightsVersion == uploadedTerrainVersion)) {
        if (source == nullptr) {
            uploadedTerrain = nullptr;
        }

        return;
    }

    const std::vector<std::uint32_t> words = packTerrainHeights(*source);
    const VkDeviceSize bytes = words.size() * sizeof(std::uint32_t);
    device.waitIdle();
    terrainHeights = gpuBufferHolding(device, uploads, words.data(), bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    uploadedTerrain = source;
    uploadedTerrainVersion = description.terrainHeightsVersion;
}

/*
* The atmosphere's numbers for this frame: the camera's radius, the sun the sky is lit by (the brightest directional
* light, as it is above the air) and its disc as drawn (its radiance through the air down to the camera, sky_object.h),
* and the frame's own ambient light, to which the sky's is added.
*/
GpuAtmosphere VulkanRenderer::packFrameAtmosphere(const FrameDescription& description, const GpuLights& lights) const {
    const Atmosphere& air = *description.lighting.atmosphere;
    AtmosphereFrame frame;
    frame.viewRadius = cameraAtmosphereRadius;
    frame.ambient = Vec3{lights.ambient[0], lights.ambient[1], lights.ambient[2]};
    const AtmosphereSkyLights skyLights = atmosphereSkyLights(description.lighting.directionalLights);

    if (skyLights.sun >= 0) {
        const DirectionalLight& light = description.lighting.directionalLights[static_cast<std::size_t>(skyLights.sun)];
        frame.towardsSun = light.direction.normalized() * -1.0f;
        frame.sunLight = light.colour * light.intensity;
        frame.discAngularRadius = light.angularRadius * air.sunDiscScale;

        if (frame.discAngularRadius > 0.0f) {
            const DirectionalLight through = throughAtmosphere(light, air, cameraAtmosphereRadius);
            frame.sunDisc = discRadiance(through.colour * through.intensity, frame.discAngularRadius);
        }
    }

    // The moon's disc is lit by the sun, so drawn only with one: its light shared over the lit part of the disc.
    if (skyLights.moon >= 0) {
        const DirectionalLight& light = description.lighting.directionalLights[static_cast<std::size_t>(skyLights.moon)];
        frame.towardsMoon = light.direction.normalized() * -1.0f;
        frame.moonLight = light.colour * light.intensity;
        frame.moonDiscAngularRadius = light.angularRadius * air.moonDiscScale;
        const float litShare = lommelSeeligerDiscShare(moonPhaseAngle(frame.towardsSun, frame.towardsMoon));

        if (skyLights.sun >= 0 && frame.moonDiscAngularRadius > 0.0f && litShare > minMoonDiscShare) {
            const DirectionalLight through = throughAtmosphere(light, air, cameraAtmosphereRadius);
            frame.moonDisc = discRadiance(through.colour * through.intensity, frame.moonDiscAngularRadius) * (1.0f / litShare);
        }
    }

    return packAtmosphere(air, frame);
}

/*
* Clustered shading's light lists, written by cluster_lights.comp from this frame's lights and grid (in the frame's
* scene set, bound at the compute bind point, which keeps its own sets apart from the graphics passes'), one invocation
* per cluster. Two barriers order the lists between the passes, since only the GPU touches them:
* - before: last frame's main pass and fog grid may still be reading them (frames in flight), so those reads must
*   finish before this pass overwrites them. A write after a read needs only that order, no caches made visible: no
*   source access.
* - after: this frame's main pass and fog grid read what this pass wrote, so the compute writes are made visible to
*   fragment and compute shader reads (written back from the compute units' caches, and the reading caches invalidated).
*/
void VulkanRenderer::buildClusterLists(FrameContext& frame, VkDescriptorSet sceneSet) {
    const VkCommandBuffer commands = frame.commands;
    bufferBarrier(commands, clusterMasks.get(), {VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_NONE},
                  {VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT});

    vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, clusterLightsPipeline->get());
    bindScene(commands, *sceneLayout, bindlessTextures->getSet(), sceneSet, VK_PIPELINE_BIND_POINT_COMPUTE);
    vkCmdDispatch(commands, workgroupCount(static_cast<std::uint32_t>(clusterCount(clusterGrid)), clusterGroupSize), 1, 1);

    bufferBarrier(commands, clusterMasks.get(), {VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT},
                  {VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT});
}
