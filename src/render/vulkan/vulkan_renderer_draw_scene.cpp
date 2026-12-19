#include "render/vulkan/vulkan_renderer.h"
#include "core/profiler.h"
#include "render/gpu/camera_relative.h"
#include "render/gpu/ddgi_sampling.h"
#include "render/gpu/gpu_depth_range.h"
#include "render/gpu/shadow_culling.h"
#include "render/gpu/taa.h"
#include "render/vulkan/render_pass.h"
#include "render/vulkan/vulkan_renderer_parts.h"
#include "scene/culling.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

/*
* Everything up to tone mapping, into the frame textures (already the frame's size): lights chosen, shadows, the main
* pass and bloom, with the UI drawn into its own image on the way. Leaves the scene image readable and no pass open,
* and returns how tone mapping should mix in the bloom.
*/
BloomComposite VulkanRenderer::drawScene(FrameContext& frame, const FrameDescription& description, const RenderSettings& settings,
                                         ImDrawData* ui) {
    stats = RenderStats{};
    stats.gpu = std::exchange(unreportedGpuTimings, GpuTimings{});
    stats.clothTicks = std::exchange(unreportedClothTicks, 0u);
    stats.cloth = std::exchange(unreportedClothTimings, ClothPassTimings{});
    showShapes(description);
    beginGpuPass(frame, GpuPass::Cloth);
    runCloths(frame.commands);
    endGpuPass(frame, GpuPass::Cloth);

    // Video memory as this frame begins: the driver's figures are fetched again once per frame number.
    device.startMemoryFrame(++memoryFrameNumber);
    stats.videoMemory = summariseVideoMemory(device.getHeapMemory(), device.reportsMemoryBudget());
    stats.videoMemory.meshBytes = meshPool->getUsedBytes();
    stats.videoMemory.meshHeldBytes = meshPool->getHeldBytes();

    Camera camera = description.camera;
    camera.setAspectRatio(getFrameAspectRatio());

    viewProjection = toGpuDepthRange(camera.getProjectionMatrix()) * camera.getViewMatrix();
    relativeViewProjection = cameraRelativeViewProjection(camera);
    cameraOrigin = camera.getPosition();
    cameraScreenScale = camera.getProjectionMatrix().values[1][1];

    // Temporal anti-aliasing: the main pass, and everything drawn with it, moves by this frame's jitter; the motion
    // vectors and the reprojection use the camera without it, and last frame's camera made to take this frame's
    // camera-relative points (or this frame's, when there is none). FSR and DLSS, when they upscale, want a longer cycle.
    const TaaSettings& antiAliasing = settings.taa;
    const bool temporal = temporalAntiAliasing(settings.upscaling);
    frameUpscaler = activeUpscaler(settings.upscaling, upscalerSupport());
    const bool vendorUpscales = frameUpscaler == Upscaler::Fsr || frameUpscaler == Upscaler::Dlss;
    const std::uint32_t jitterPhases = vendorUpscales ? jitterPhaseCount(sceneSize, frameWidth) : taaJitterFrames;
    motionViewProjection = relativeViewProjection;
    const Vec2 jitter = temporal && antiAliasing.jitter ? taaJitter(taaFrame, jitterPhases) : Vec2{};
    frameJitter = jitter;
    relativeViewProjection = jitteredClip(relativeViewProjection, jitter, static_cast<float>(sceneSize.width), static_cast<float>(sceneSize.height));

    const Mat4 previousViewProjection = previousCamera.known
                                            ? previousRelativeViewProjection(previousCamera.viewProjection, previousCamera.origin, cameraOrigin)
                                            : motionViewProjection;
    previousMotionViewProjection = previousViewProjection;

    // From this frame's clip space (without the jitter) to last frame's, for bounce light, reflections and anti-aliasing.
    const Mat4 reprojection = taaReprojection(motionViewProjection, previousViewProjection);
    clusterGrid = makeClusterGrid(camera, static_cast<int>(sceneSize.width), static_cast<int>(sceneSize.height));
    const Frustum cameraFrustum = Frustum::fromClipMatrix(viewProjection, ClipDepth::OneToZero);

    // Sunlight and moonlight (every directional light) reach the camera through the air, which dims and reddens them,
    // before they are ranked: the brightest as it arrives gets the shadow cascades, so once the sun has set (its light
    // through the air nothing) the moon has them.
    const std::optional<Atmosphere>& air = description.lighting.atmosphere;
    cameraAtmosphereRadius = air ? atmosphereViewRadius(*air, cameraOrigin.y) : 0.0f;
    std::optional<FrameLighting> throughAir;

    if (air) {
        throughAir = description.lighting;

        for (DirectionalLight& light : throughAir->directionalLights) {
            light = throughAtmosphere(light, *air, cameraAtmosphereRadius);
        }
    }

    PrioritizedLighting prioritized = prioritizeLights(throughAir ? *throughAir : description.lighting, description.lightFocus, cameraFrustum,
                                                       lightHistory, description.frameSeconds, settings.lights);
    lightHistory = prioritized.history;

    stats.pointLights = description.lighting.pointLights.size();
    stats.pointLightsInView = prioritized.pointLightsInView;
    stats.pointLightsLit = prioritized.lighting.pointLights.size();
    stats.pointLightsShadowed = static_cast<std::size_t>(std::count_if(
        prioritized.lighting.pointLights.begin(), prioritized.lighting.pointLights.end(),
        [](const PlacedPointLight& placed) { return placed.light.castsShadows; }));

    // What the camera sees, settled first: the mirror is chosen from it, and the shadows need the mirror. The GPU culls
    // every view (render/gpu/camera_culling.h); the CPU looks only at the glass (left out of every opaque view and drawn
    // last, sorted: render/gpu/transparency.h) and the mirror's candidates, and the counts come from the GPU a frame or
    // two late. A comparison asked for (cull-compare) has the CPU make its own lists this frame, to compare once the
    // GPU's are read back.
    cpuClock.lap(CpuStage::Setup, profilerSeconds());
    const bool comparing = cullCompareAsked;
    cullCompareAsked = false;
    const CameraCullFrame cullFrame = cameraCullTable.update(
        description, [this](MeshHandle mesh) { return meshes.at(mesh.index)->getPlacement(); },
        [this](MeshHandle mesh) { return mesh.index < meshes.size() && meshes[mesh.index] && meshes[mesh.index]->changedShape(); });

    // The camera's mesh clusters, while switched on: culled after its draws, and drawn by mesh shaders where the GPU has
    // them, whose buffers' addresses go in the frame's uniform block (written below), so the list is made ready first.
    const bool cullsClusters = settings.meshClusters && cullFrame.drawOrder.pooled > 0;
    const bool drawsClusters = cullsClusters && device.supportsMeshShaders();

    // Two-pass occlusion needs the clusters drawn by mesh shaders and their depth drawn first (docs/research/OCCLUSION.md).
    const bool occludesClusters = drawsClusters && settings.meshClusterOcclusion && settings.depthPrepass;
    frameMeshClusterBuffers = MeshClusterBuffers{};

    if (cullsClusters) {
        const VulkanMeshClusterCulling::ListAddresses list = meshClusterCulling->prepare(frame.frameIndex);

        if (drawsClusters) {
            frameMeshClusterBuffers = MeshClusterBuffers{list.items,  list.totals, meshPool->getClusterAddress(), meshPool->getClusterVertexAddress(),
                                                         meshPool->getTriangleWordAddress(), meshPool->getVertexAddress()};
        }
    }

    const std::vector<std::size_t> glassSeen = visibleDraws(description.draws, cullFrame.glass, cameraFrustum);
    const std::vector<std::size_t> mirrorCandidates = visibleDraws(description.draws, cullFrame.flatFaced, cameraFrustum);
    stats.drawn = lastCameraCull.drawn + glassSeen.size();
    // The cells' empty slots are no draws (scene/still_draws.h).
    const std::size_t realDraws = description.draws.size() - std::min(description.stillEmptySlots, description.draws.size());
    stats.culled = realDraws - std::min(stats.drawn, realDraws);
    const bool clustersCulled = settings.meshClusters && lastMeshClusters;
    const auto clusterTotal = [&](std::uint32_t list, std::uint32_t word) -> std::size_t {
        return clustersCulled ? lastMeshClusters->totals[list][word] : 0u;
    };
    stats.meshClustersTested = clusterTotal(MESH_CLUSTER_EARLY, MESH_CLUSTER_TOTAL_TESTED);
    stats.meshClustersKept = clusterTotal(MESH_CLUSTER_EARLY, MESH_CLUSTER_TOTAL_KEPT) + clusterTotal(MESH_CLUSTER_LATE, MESH_CLUSTER_TOTAL_KEPT);
    stats.meshClusterTriangles = clusterTotal(MESH_CLUSTER_EARLY, MESH_CLUSTER_TOTAL_TRIANGLES) + clusterTotal(MESH_CLUSTER_LATE, MESH_CLUSTER_TOTAL_TRIANGLES);
    stats.meshClusterOcclusion = clustersCulled && lastMeshClusters->occlusion;
    stats.meshClustersLate = clusterTotal(MESH_CLUSTER_LATE, MESH_CLUSTER_TOTAL_KEPT);
    stats.meshClustersHidden = clusterTotal(MESH_CLUSTER_LATE, MESH_CLUSTER_TOTAL_CANDIDATES) - stats.meshClustersLate;
    const VulkanBonePosing::Collected bones = lastBones.value_or(VulkanBonePosing::Collected{});
    stats.boneTrees = bones.trees;
    stats.boneTreesStill = bones.still;
    stats.bonesAsked = bones.bonesAsked;
    stats.bonePool = bones.pool;
    stats.virtualShadowPages = settings.virtualShadows.enabled ? lastVirtualShadowCounts : std::nullopt;
    stats.virtualShadowCasters = settings.virtualShadows.enabled ? lastVirtualShadowCasters : std::nullopt;
    stats.virtualShadowDrawn = settings.virtualShadows.enabled ? lastVirtualShadowDrawn : std::nullopt;
    const TwigTally twigTally = lastTwigTally.value_or(TwigTally{});
    stats.twigsTested = twigTally.tested;
    stats.twigsKept = twigTally.kept;
    stats.twigsSwaying = twigTally.swaying;
    stats.twigFarBricks = twigTally.farBricks;
    stats.twigFarNodes = twigTally.farNodes;
    stats.twigFarMerged = twigTally.farMerged;
    stats.twigFarClusters = twigTally.farClusters;
    stats.twigFarTriangles = twigTally.farTriangles;
    const std::array<std::uint32_t, MESH_CLUSTER_LEAF_TALLY_WORDS> leafTally = clustersCulled ? lastMeshClusters->leafTally : std::array<std::uint32_t, MESH_CLUSTER_LEAF_TALLY_WORDS>{};
    stats.twigFarLeavesTested = leafTally[0];
    stats.twigFarLeavesHidden = leafTally[1];
    stats.twigFarLeavesLateTested = leafTally[2];
    stats.twigFarLeavesLateHidden = leafTally[3];

    for (std::size_t level = 0; level < twigTally.levelTwigs.size(); ++level) {
        stats.twigsByLevel[level] = twigTally.levelTwigs[level];
        stats.twigTrianglesByLevel[level] = twigTally.levelTriangles[level];
    }
    cpuClock.lap(CpuStage::Frustum, profilerSeconds());

    // Reflections (render/gpu/screen_reflections.h) reflect last frame's smoothed picture and read the main pass's
    // surfaces, so they need the anti-aliasing on. A flat mirror's picture (render/gpu/planar_reflection.h) goes with
    // them; ray-traced reflections are exact anyway.
    validateReflections(settings.reflections);
    const bool screenReflections = temporal && settings.reflections.enabled;
    const bool rayReflections = tracesRays(settings, rayTracing != nullptr) && settings.reflections.rayTraced && reflections->tracesRays();
    lastMirror = screenReflections && !rayReflections && settings.reflections.planarMirrors > 0
                     ? choosePlanarMirror(description.draws, mirrorCandidates, cameraOrigin, settings.reflections.planarMaxRoughness, lastMirror)
                     : std::nullopt;
    const std::optional<MirrorPlane> mirror = lastMirror;

    // Without the ray-traced search for light off mirrors, each light in front of a flat smooth metal face gets its image
    // behind the glass (render/gpu/mirrored_light.h): one more spotlight, shining out through the face, after the frame's
    // own. Its source's slot is the one packLighting gives it, since the drawable lights keep their order.
    validateMirroredLights(settings.mirroredLights);
    const bool searchesMirrors = tracesRays(settings, rayTracing != nullptr) && settings.mirroredLights.enabled && settings.depthPrepass;

    if (!searchesMirrors) {
        const std::vector<PlacedSpotLight> images = chooseImageLights(selectDrawableLights(prioritized.lighting), description.draws, settings.mirroredLights);
        prioritized.lighting.spotLights.insert(prioritized.lighting.spotLights.end(), images.begin(), images.end());
        stats.imageLights = images.size();
    }

    GpuLights lights = packLighting(prioritized.lighting, cameraOrigin);
    ensureShadowAtlas(shadowAtlasSizeFor(settings.shadows));
    updateSunShadowFit(settings.shadows, camera);
    const float fittedSunDistance = fittedShadowDistance(sunShadowFit);
    // The mirror's own sun cascades (render/gpu/shadow_map.h, MirrorShadowView), for what it shows behind the camera.
    const std::optional<MirrorShadowView> mirrorShadows = mirror ? std::optional<MirrorShadowView>{MirrorShadowView{
                                                                       mirroredCamera(camera, *mirror), mirrorCascadesStart(camera, *mirror),
                                                                       fittedShadowDistance(mirrorShadowFit)}}
                                                                 : std::nullopt;
    ShadowPlan shadows = planShadows(prioritized.lighting, camera, shadowLayout, settings.shadows, fittedSunDistance, mirrorShadows);
    holdStaggeredCascades(shadows, lastShadowPlan, cameraOrigin, settings.shadows, ++shadowFrame);
    lastShadowPlan = shadows;
    attachShadows(lights, shadows);

    // Glass anywhere in the world (a window off screen still shades what is on it) tints the shadowed lights passing it
    // (render/gpu/transparency.h): by rays while ray tracing is on, exactly, else through the coloured shadow maps, made
    // the first time they are drawn (before the shadows are prepared: new maps redraw every tile).
    validateTransparency(settings.transparency);
    // The culling table lists every glass draw (still ones kept), so this does not walk every draw.
    const bool glassInWorld = !cullFrame.glass.empty();
    const bool glassShadows = tracesRays(settings, rayTracing != nullptr) && settings.transparency.glassShadows && glassInWorld;
    const bool colouredShadows = glassShadowPipeline && drawsColouredShadowMaps(settings.transparency, glassInWorld, glassShadows);

    if (colouredShadows) {
        ensureGlassShadowMaps(shadowLayout.size());
    }

    if (!shadows.directional.empty() && shadows.directional[0].cascades > 0) {
        stats.sunShadowDistance = std::min({settings.shadows.directionalDistance, camera.getFarPlane(), fittedSunDistance});
    }

    // What every view draws is laid out before anything is recorded (the frame's draw list: the GPU's regions and the
    // CPU's glass entries), so the scene buffers can be written once and the passes only draw. Each view draws the levels
    // of detail its distances and pixels allow (scene/level_of_detail.h). The camera's are chosen by the output's height, not the render's:
    // the upscalers rebuild the output's detail from jittered frames, and chosen by the render's, DLSS Quality pulled
    // every switch a third closer (docs/research/LOD.md, Hiding the switches).
    validateLevelOfDetail(settings.levelOfDetail);
    cpuClock.lap(CpuStage::Lights, profilerSeconds());
    // Drawn by mesh shaders, the meshes with cluster levels keep their own mesh and the cut coarsens them (ROADMAP phase
    // 21, 2e); their old levels serve the shadows, the captures and GPUs without mesh shaders.
    LevelView cameraLevels = cameraLevelView(cameraOrigin, static_cast<float>(frameHeight), camera.getVerticalFov(), settings.levelOfDetail);
    cameraLevels.clusterLevels = drawsClusters;
    cameraThinning = thinningErrorPerMetre(cameraLevels);
    stats.drawnByLevel = lastCameraCull.levels;
    stats.drawnTriangles = lastCameraCull.triangles;
    stats.drawnCutOutTriangles = lastCameraCull.cutOutTriangles;

    // Every GPU list gets room for every draw (a draw is drawn at most once in each); the camera's first.
    const std::size_t listEntries = description.draws.size();
    DrawListLayout drawList;
    drawList.reserve(listEntries);

    // The planting cells round the camera (render/vulkan/vulkan_planting.h), on by themselves while the field's looks draw
    // plants, and the placed plants' table, blocks and boxes (render/vulkan/vulkan_placed_drawing.h): the cells made and
    // dropped are shadow tiles' changes, and the scene set points at their buffers.
    PlantingCellSettings plantingCells = settings.planting;
    plantingCells.enabled = plantingCells.enabled || !description.plantedParts.empty();
    const bool plantsCells = planting->prepare(description.planting, description.plantingVersion, description.terrainHeights, plantingCells, cameraOrigin,
                                               frame.frameIndex);
    const bool drawsPlaced = placedDrawing->prepare(description, *planting, [this](MeshHandle mesh) { return meshes.at(mesh.index)->getPlacement(); },
                                                    frame.frameIndex);
    framePlaced = drawsPlaced ? std::optional{frame.frameIndex} : std::nullopt;

    // The camera's twigs (render/vulkan/vulkan_twig_drawing.h): drawn by mesh shaders with Passes "Twigs" on where the
    // placed plants carry twig sets; then the camera's view takes the twig parts and leaves the cards they replace.
    const bool drawsTwigs = drawsPlaced && drawsClusters && settings.twigs &&
                            twigDrawing->prepare(placedDrawing->getTable(frame.frameIndex),
                                                 [this](MeshHandle mesh) { return meshes.at(mesh.index)->getPlacement(); }, meshPool->getClusterRecords(),
                                                 frame.frameIndex);
    frameTwigs = drawsTwigs ? std::optional{frame.frameIndex} : std::nullopt;
    cameraLevels.twigs = drawsTwigs;

    // The wind (render/gpu/wind.h): whether things sway this frame, for the shadow tiles that sway.
    validateWind(settings.wind);
    const WindSettings* sway = description.wind && settings.wind.enabled && settings.wind.sway ? &settings.wind : nullptr;

    // The swaying trees' bones (render/vulkan/vulkan_bone_posing.h): posed while things sway and placed plants carry skeletons.
    const bool posesBones = drawsPlaced && sway != nullptr &&
                            bonePosing->prepare(placedDrawing->getTable(frame.frameIndex), description.plantedParts,
                                                static_cast<std::uint32_t>(planting->getPlantsBytes() / sizeof(GpuPlacedPlant)), settings.wind.bones,
                                                frame.frameIndex);
    frameBones = posesBones ? std::optional{frame.frameIndex} : std::nullopt;

    // The lianas' anchors' trees found while the bones are posed (render/vulkan/vulkan_liana_trees.h): room for two a
    // record held, before the scene set names it.
    const std::uint32_t lianaAnchors = static_cast<std::uint32_t>(2 * description.lianaShapes.slots.size() * description.lianaShapes.perSlot);

    if (posesBones && lianaAnchors > 0) {
        lianaTrees->prepare(lianaAnchors);
    }

    // Whether the anchors' motions were worked out this frame (after the bones), for the cluster passes' liana bounds.
    bool lianasMoved = false;
    ShadowDraws shadowDraws = prepareShadowDraws(description, shadows.tiles, drawList, colouredShadows, settings.levelOfDetail, sway, cullFrame,
                                                 placedDrawing->getShadowChanges());
    stats.shadowDrawn += lastCameraCull.shadowDrawn;
    stats.shadowCulled += lastCameraCull.shadowCulled;

    // The shaders read a tile's coloured shadow map only where it holds glass.
    for (std::size_t tile = 0; tile < shadows.tileData.size(); ++tile) {
        markTileGlass(shadows.tileData[tile], shadowDraws.tileGlass[tile]);
    }

    cpuClock.lap(CpuStage::Shadows, profilerSeconds());

    // The probe round the camera is captured while reflections run, a few faces a frame (probeCaptureStep), each from the
    // place its cycle started. Each face drawn draws what its own view holds, those entries following the shadow
    // tiles' in the draw list.
    const bool captureProbe = screenReflections && settings.reflections.probe;
    ProbeCaptureStep probeStep{};
    const float probeFar = settings.reflections.probeFar;
    // The probe's six faces, then the flat mirror's view, which draws the same way: each one drawn this frame, which (a
    // face, or cubeFaceCount the mirror) and its view.
    std::vector<CaptureCull> captureViews;
    // What each capture draws (the GPU's commands, filled in once it culls), and where its list starts.
    std::array<PassDraws, cubeFaceCount + 1> capturePasses{};
    std::array<std::uint32_t, cubeFaceCount + 1> captureBases{};

    // The probe's images are bound by the reflection pass even with the probe off, so they exist whenever it runs.
    if (screenReflections && reflectionProbe->getSize() == 0) {
        reflectionProbe->ensureSize(static_cast<std::uint32_t>(settings.reflections.probeSize));
    }

    if (captureProbe) {
        if (reflectionProbe->getSize() != static_cast<std::uint32_t>(settings.reflections.probeSize)) {
            device.waitIdle();
            reflectionProbe->ensureSize(static_cast<std::uint32_t>(settings.reflections.probeSize));
        }

        probeStep = probeCaptureStep(probeNextFace, settings.reflections.probeFacesPerFrame, !reflectionProbe->hasCapture());

        if (probeStep.startsCycle) {
            probeCycleOrigin = cameraOrigin;
        }

        // A face is probeSize pixels across a quarter turn, so it draws coarser levels than the camera.
        for (int face = probeStep.firstFace; face < probeStep.firstFace + probeStep.faceCount; ++face) {
            captureViews.push_back(CaptureCull{face, probeFaceCullView(face, probeCycleOrigin, probeFar, static_cast<float>(reflectionProbe->getSize()),
                                                                       settings.levelOfDetail)});
            probeThinning = thinningErrorPerMetre(captureViews.back().view.levels);
        }
    }

    // The flat mirror's picture, its image bound by the reflection pass whenever that runs. Culled by its own view with
    // the mirror for its near side, so what is behind the mirror is not drawn at all.
    const RenderSize mirrorSize = planarRenderSize(sceneSize, settings.reflections.planarScale);

    if (screenReflections && !(planarReflection->getSize() == mirrorSize)) {
        device.waitIdle();
        planarReflection->ensureSize(mirrorSize);
    }

    const Mat4 mirrorViewProjection = mirror ? planarViewProjection(motionViewProjection, planeRelativeTo(*mirror, cameraOrigin)) : Mat4::identity();

    if (mirror) {
        captureViews.push_back(CaptureCull{cubeFaceCount, mirrorCullView(mirrorViewProjection, cameraOrigin, *mirror, static_cast<float>(mirrorSize.height),
                                                                         camera.getVerticalFov(), settings.levelOfDetail)});
        mirrorThinning = thinningErrorPerMetre(captureViews.back().view.levels);
    }

    // Each capture's list: a region as big as the draws, its view culled with the camera's below.
    for (const CaptureCull& capture : captureViews) {
        captureBases[static_cast<std::size_t>(capture.capture)] = drawList.reserve(listEntries);
    }

    stats.probeTriangles += lastCameraCull.probeTriangles;
    cpuClock.lap(CpuStage::Captures, profilerSeconds());

    // The transparent draws the camera sees, far to near, their entries last in the draw list.
    const SortedTransparentDraws transparent = sortTransparentDraws(description.draws, glassSeen, cameraOrigin, drawList.size());
    const std::vector<std::uint32_t> transparentEntries(transparent.order.begin(), transparent.order.end());
    drawList.append(transparentEntries);

    // Glass binds the reflection probe's light even while it does not read it: a one-texel probe stands in when there
    // has never been one (reflections off), replaced when reflections make the real one.
    if (!transparent.batches.empty() && reflectionProbe->getSize() == 0) {
        reflectionProbe->ensureSize(1);
    }

    // Whether anything may trace rays this frame (render/gpu/render_settings.h): each ray-traced feature below asks.
    const bool rays = tracesRays(settings, rayTracing != nullptr);

    // The light probes, in cascades round what the game's ProbeCascades follows (the camera): their atlases readied
    // first, since the scene set points at them.
    const GlobalIlluminationSettings& illumination = settings.globalIllumination;
    const bool traceProbes = tracesProbes(description, settings);
    std::vector<ProbeCascade> probes;

    if (traceProbes) {
        const ProbeCascades& followed = *description.lighting.probeCascades;
        probes = probeCascadesAround(followed.followCamera ? cameraOrigin : followed.centre, probeCascadeLayout(illumination),
                                     illumination.selfShadowBias);
    }

    // The lights the probe rays' hits may need (those reaching the coarsest cascade, which holds the rest), and whether
    // any of them is fast.
    const ProbeHitLights hitLights = traceProbes ? probeHitLights(lights, cameraOrigin, probes.back().volume, illumination.fastLights) : ProbeHitLights{};

    if (traceProbes) {
        ddgi->prepare(frame.commands, probes, illumination, description.draws, cameraOrigin, frame.frameIndex);
        stats.probes = countProbeStates(ddgi->getProbeStates());
    }

    // Lights reflected off mirrors (render/gpu/mirrored_light.h): each fast light with each smooth shiny surface it
    // reaches, the light found by rays from what the depth prepass drew. Its images are made the first time (nothing
    // reads them before), and remade with the frame's size after that. (Its settings were checked with the image lights.)
    const std::optional<Mat4> inverseViewProjection = inverse(relativeViewProjection);
    std::vector<MirrorPair> mirrorPairs;

    if (rays && settings.mirroredLights.enabled && settings.depthPrepass && inverseViewProjection) {
        mirrorPairs = chooseMirrorPairs(lights, description.draws, cameraOrigin, settings.mirroredLights);
    }

    const bool mirrorLight = !mirrorPairs.empty();

    if (mirrorLight && !mirroredLights->hasImages()) {
        mirroredLights->ensureSize(sceneSize);
    }

    // Ambient occlusion (render/gpu/ambient_occlusion.h) from the depth prepass's depths, denoised while there is no
    // anti-aliasing to average its noise or it gathers bounce light, whose noise is far stronger. It gathers from last
    // frame's finished picture, still what finishedScene points at, unless the light probes hold the bounce light already.
    // Its images are made the first time, as the mirrored lights' are.
    validateAmbientOcclusion(settings.ambientOcclusion);
    const bool occlusion = settings.ambientOcclusion.enabled && settings.depthPrepass && inverseViewProjection;
    const bool gathersLight = occlusion && settings.ambientOcclusion.indirect && previousPictureUsable && previousCamera.known && probes.empty();
    const bool occlusionBlurred = occlusion && (!temporal || gathersLight) && settings.ambientOcclusion.denoisePasses > 0;

    // Its result averaged over the frames before while anti-aliasing turns its noise each frame (the accumulation); a
    // frame without it in between starts the average afresh.
    const bool occlusionAccumulates = occlusion && temporal && settings.ambientOcclusion.temporal;

    if (!occlusion) {
        ambientOcclusion->forgetHistory();
    }

    // Made the first time, and again when half resolution is switched (the GPU may still read the old ones then).
    if (occlusion && !ambientOcclusion->fits(sceneSize, settings.ambientOcclusion.halfResolution)) {
        if (ambientOcclusion->hasImages()) {
            device.waitIdle();
        }

        ambientOcclusion->ensureSize(sceneSize, settings.ambientOcclusion.halfResolution);
    }

    // Contact shadows (render/gpu/contact_shadows.h) for the brightest directional light, the one with the cascades, and
    // the shadowed point and spot lights lighting the focus most brightly, marched through the prepass's depths; their
    // masks made the first time, as ambient occlusion's is. The picks are remembered so they keep their channels.
    validateContactShadows(settings.contactShadows);
    const std::vector<DirectionalLight>& sunLights = prioritized.lighting.directionalLights;
    const bool contactPossible = settings.contactShadows.enabled && settings.depthPrepass && inverseViewProjection;
    ContactShadowFrame contact;
    contact.sun = contactPossible && !sunLights.empty() && sunLights.front().castsShadows && sunLights.front().direction.lengthSquared() > 0.0f;

    if (contactPossible) {
        contact.lights = chooseContactLights(prioritized.lighting, description.lightFocus, contactLightHistory, settings.contactShadows.localLights,
                                             settings.lights.incumbentAdvantage);
    }

    contactLightHistory.clear();
    for (const ContactLightPick& pick : contact.lights) {
        contactLightHistory.push_back(pick.entity);
    }

    // The sun's virtual shadow maps (render/gpu/virtual_shadows.h): the clipmap moved to the camera and this frame's
    // record written before the scene set points at it; marked after the prepass, which they need. The sun is the one
    // with the cascades.
    validateVirtualShadows(settings.virtualShadows);
    const bool sunCasts = !sunLights.empty() && sunLights.front().castsShadows;
    VirtualShadowSettings pageSettings = settings.virtualShadows;
    pageSettings.enabled = pageSettings.enabled && settings.depthPrepass && inverseViewProjection && sunCasts;
    virtualShadows->prepare(frame.frameIndex, pageSettings, cameraOrigin, sunCasts ? sunLights.front().direction : Vec3{},
                            settings.shadows.directionalCasterReach, settings.shadows.normalOffsetTexels,
                            inverseViewProjection.value_or(Mat4::identity()),
                            static_cast<float>(sceneSize.width), static_cast<float>(sceneSize.height));

    // Their casters (ROADMAP phase 21 4c-i): one more shadow view of the camera's culling, round every level the screen
    // may mark (to the farthest surface the cascades' fit measured, else the far plane), its list a region of the draw
    // list like a shadow tile's; its clusters culled after the camera's, by its own passes. With mesh shaders only, which
    // draw them into the pages (4c-ii): their list and the page pairs by address in the frame's uniform block, so made
    // ready here, before the scene set is written.
    std::optional<GpuCameraCull> virtualShadowView;
    frameVirtualShadowBuffers = {};

    if (virtualShadows->runs() && drawsClusters && virtualShadows->getClipmap()) {
        const float farthest = std::min(camera.getFarPlane(), fittedSunDistance);
        const int casterLevels =
            virtualShadowCasterLevels(pageSettings, farthest, camera.getVerticalFov(), camera.getAspectRatio(), virtualShadows->getLevelBias());
        virtualShadowView = packVirtualShadowCull(virtualShadowCasterBox(*virtualShadows->getClipmap(), casterLevels), cameraLevels);
        virtualShadowView->mainBase = drawList.reserve(listEntries);
        virtualShadowView->motionBase = virtualShadowView->mainBase;
        frameVirtualShadowBuffers = {virtualShadows->pairAddress(frame.frameIndex), virtualShadowClusters->prepare(frame.frameIndex).items};
        virtualShadows->markPoolDrawn(frame.frameIndex);
    }

    if (contact.runs() && !contactShadows->hasImages()) {
        contactShadows->ensureSize(sceneSize);
    }

    // Volumetric fog (render/gpu/volumetric_fog.h), its grid readied before the scene set points at it: the grid's camera
    // is the camera without the jitter (the froxels' own samples move instead), its samples turned every frame.
    GpuFog frameFog = fog->prepare(description.lighting.fogLayers, settings.fog, motionViewProjection, cameraOrigin, !probes.empty(), memoryFrameNumber,
                                   camera.getFarPlane());
    // The fast lights (the flashlight) lit fresh outside the fog's history, so it does not trail behind them.
    markFastFogLights(frameFog, lights.fastPoints, lights.fastSpots, settings.fog);

    // The wind force field (render/gpu/wind.h): its windows round the camera and the frame's time, before the scene set
    // is written with its record.
    frameWind = wind->prepare(description.wind ? &*description.wind : nullptr, settings.wind, cameraOrigin, description.frameSeconds);

    // The draws pose bound vertices only on a frame the bones pass runs (below), by the stamp it will claim with.
    frameWind.flags[1] = frameBones && wind->runs() ? static_cast<std::int32_t>(bonePosing->getNextStamp()) : 0;

    // The camera's culling view, and the placed plants' views (render/vulkan/vulkan_placed_drawing.h) before the scene set
    // points at their entries: the camera, the probe faces captured this frame and the shadow tiles drawing their casters.
    // The mirror draws only flat-faced draws, which plants are not. The camera builds no velocity list: the main pass
    // writes the motion vectors itself (triangle_motion.vert).
    const GpuCameraCull cameraCull = packCameraCull(cameraFrustum, cameraLevels, false, false, 0.0f);
    placedViewNumbers = PlacedViewNumbers{};

    if (drawsPlaced) {
        std::vector<GpuCameraCull> faces;
        std::vector<int> faceNumbers;

        for (const CaptureCull& capture : captureViews) {
            if (capture.capture < cubeFaceCount) {
                faces.push_back(packCaptureCull(capture.view));
                faceNumbers.push_back(capture.capture);
            }
        }

        setPlacedViews(cameraCull, faces, faceNumbers, shadowDraws, virtualShadowView, frame.frameIndex);
    }

    // The placed views that sway, whose trees the bones pass poses: the camera (view 0), the tiles drawn swaying, the sun's
    // virtual shadow casters (a tree off screen sways in its shadow on screen).
    swayingPlacedViews.clear();

    if (frameBones) {
        swayingPlacedViews.push_back(0);

        for (const ShadowTileDraw& drawing : shadowDraws.tiles) {
            if (drawing.sways && drawing.placedView) {
                swayingPlacedViews.push_back(*drawing.placedView);
            }
        }

        if (placedViewNumbers.virtualShadow) {
            swayingPlacedViews.push_back(*placedViewNumbers.virtualShadow);
        }
    }

    // Sky visibility (render/gpu/sky_visibility.h): the grid baked before the frame began (bakeSkyVisibility), its changed
    // points copied up before the fog and the main pass read them.
    const bool readsSkyVisibility = readsSkyGrid(description, settings);

    if (readsSkyVisibility) {
        skyVisibility->record(frame.commands, frame.frameIndex);
    }

    // Written straight into this frame's upload memory: no copy pass, since the GPU reads them where they are.
    cpuClock.lap(CpuStage::Setup, profilerSeconds());
    debugLines->upload(frame.frameIndex, description.debugLines, description.debugScreenLines, displayOutput.whiteLevel);
    cpuClock.lap(CpuStage::Lines, profilerSeconds());
    const VkDescriptorSet sceneSet = writeScene(frame, description, lights, shadows, drawList, settings, probes,
                                                hitLights, mirrorPairs, occlusion, occlusionBlurred, occlusionAccumulates, gathersLight, glassShadows, frameFog,
                                                readsSkyVisibility, contact);
    cpuClock.lap(CpuStage::Pack, profilerSeconds());

    if (ui != nullptr) {
        beginGpuPass(frame, GpuPass::DebugUi);
        overlay->drawUi(frame, ui, frameWidth, frameHeight);
        endGpuPass(frame, GpuPass::DebugUi);
    }

    // Every view's lists culled on the GPU into the draw list just written, before anything draws from it: the camera
    // first, then each capture drawn this frame, then each shadow tile drawn, all together. The groups' styles are kept
    // for the counts read back, and for a comparison the CPU's lists and the records.
    beginGpuPass(frame, GpuPass::CameraCull);
    std::vector<GpuCameraCull> cullViews{cameraCull};
    cullViews[0].mainBase = 0;
    cullViews[0].motionBase = 0;
    std::vector<CullViewKind>& kinds = cullFrameViews[frame.frameIndex];
    kinds.clear();

    for (const CaptureCull& capture : captureViews) {
        GpuCameraCull view = packCaptureCull(capture.view);
        view.mainBase = captureBases[static_cast<std::size_t>(capture.capture)];
        view.motionBase = view.mainBase;
        cullViews.push_back(view);
        kinds.push_back(CullViewKind{capture.capture, false, false});
    }

    const std::uint32_t firstShadowView = static_cast<std::uint32_t>(cullViews.size());

    for (std::size_t tile = 0; tile < shadowDraws.views.size(); ++tile) {
        cullViews.push_back(shadowDraws.views[tile]);
        kinds.push_back(CullViewKind{-1, true, shadowDraws.tiles[tile].still});
    }

    std::optional<std::uint32_t> virtualShadowCullView;

    if (virtualShadowView) {
        virtualShadowCullView = static_cast<std::uint32_t>(cullViews.size());
        cullViews.push_back(*virtualShadowView);
        kinds.push_back(CullViewKind{-1, false, false, true});
    }

    const bool clusterComparing = clusterCompareAsked && settings.meshClusters;
    clusterCompareAsked = false;
    const VkBuffer drawListBuffer = frames[frame.frameIndex].scene->drawList.describe().buffer;
    cameraCulling->cull(frame.commands, frame.descriptors, frame.frameIndex, cullFrame, cullViews, drawListBuffer, comparing || clusterComparing);
    endGpuPass(frame, GpuPass::CameraCull);
    meshClusterCompares[frame.frameIndex].reset();

    // The planting cells round the camera made this frame (render/vulkan/vulkan_planting.h), on the ground the scene's
    // heights hold (uploaded with the scene set above); then every view's placed plants culled from the cells held,
    // before the camera's mesh clusters, which take its placed plants too (phase 21, 2f). Compared, they are read back
    // for cluster-compare.
    const VkBuffer plantingGround = uploadedTerrain != nullptr ? terrainHeights.get() : noTerrainHeights.get();

    if (plantsCells) {
        beginGpuPass(frame, GpuPass::Planting);
        planting->record(frame.commands, frame.descriptors, plantingGround, frame.frameIndex);
        endGpuPass(frame, GpuPass::Planting);
    }

    const bool placedClusters = cullsClusters && drawsPlaced;
    framePlacedByClusters = placedClusters && drawsClusters;

    // bones-compare reads back this frame's placed lists with its trees and poses.
    const bool bonesComparing = bonesCompareAsked && frameBones.has_value();
    bonesCompareAsked = bonesCompareAsked && !bonesComparing;

    if (drawsPlaced) {
        if ((placedClusters && clusterComparing) || bonesComparing) {
            placedDrawing->askReadback();
        }

        beginGpuPass(frame, GpuPass::Placed);
        placedDrawing->record(frame.commands, frame.descriptors, *planting, plantingGround, frame.frameIndex);
        endGpuPass(frame, GpuPass::Placed);
    }

    // The wind's springs stepped before anything that sways is drawn or posed (the bones are first).
    if (wind->runs()) {
        beginGpuPass(frame, GpuPass::Wind);
        wind->step(frame.commands, frame.descriptors, frames[frame.frameIndex].scene->wind.describe().buffer);
        endGpuPass(frame, GpuPass::Wind);
    }

    // The swaying trees' bones posed from the springs, before the cluster passes and the shaders that will read them.
    if (frameBones && wind->runs()) {
        beginGpuPass(frame, GpuPass::Bones);
        const VulkanPlacedDrawing::ClusterInputs placed = placedDrawing->clusterInputs(frame.frameIndex);
        VulkanBonePosing::Inputs inputs;
        inputs.commands = placed.commands;
        inputs.entries = placed.entries;
        inputs.parts = placed.parts;
        inputs.plants = planting->getPlants();
        inputs.partInstances = frames[frame.frameIndex].scene->placedParts.describe();
        inputs.groupsAView = static_cast<std::uint32_t>(placedDrawing->getTable(frame.frameIndex).groups.size());
        inputs.swayingViews = swayingPlacedViews;
        inputs.textures = bindlessTextures->getSet();
        inputs.scene = sceneSet;
        inputs.screen = BoneScreen{.eye = cameraOrigin, .scale = cameraScreenScale, .still = settings.wind.bones.stillShare, .full = settings.wind.bones.fullShare};
        inputs.readBackPoses = bonesComparing || clusterComparing;

        // The lianas' anchors' trees first: nothing the bones do depends on them, and the shaders after read both.
        if (lianaAnchors > 0 && planting->getField()) {
            VulkanLianaTrees::Inputs lianaInputs;
            lianaInputs.records = lianaShapeRecords->get();
            lianaInputs.plants = planting->getPlants();
            lianaInputs.counts = planting->getCounts();
            lianaInputs.countsBytes = planting->getCountsBytes();
            lianaInputs.sets = planting->getSlots();
            lianaInputs.fieldLayers = planting->getField()->layers.size();
            lianaInputs.anchors = lianaAnchors;
            lianaInputs.eye = cameraOrigin;
            lianaInputs.fadeEnd = settings.wind.swayFadeEnd;
            lianaInputs.readBack = bonesComparing;
            lianaTrees->record(frame.commands, frame.descriptors, lianaInputs, frame.frameIndex);
        }

        bonePosing->record(frame.commands, frame.descriptors, inputs, frame.frameIndex);

        // Then the anchors' motions, as the bones just posed move them (ROADMAP phase 21 4c-vii).
        if (lianaAnchors > 0 && planting->getField()) {
            lianaTrees->recordMotions(frame.commands, frame.descriptors, inputs.textures, inputs.scene, lianaAnchors, frame.frameIndex, clusterComparing);
            lianasMoved = true;
        }

        endGpuPass(frame, GpuPass::Bones);

        if (bonesComparing) {
            bonesCompare = BonesCompare{frame.frameIndex, swayingPlacedViews, inputs.screen, cameraOrigin, settings.wind.swayFadeEnd, frameWind.wind[3], frameWind.sway[3],
                                        settings.wind.bones, description.lianaShapes};
        }
    }

    // A view as its mesh clusters (and the camera's twigs) are culled: as the camera's culling placed it, given the wind's
    // sway (the culling runs without it), so a draw swaying near the camera keeps every cluster (and twig) or, with the
    // sway's reach, culls each by its grown sphere (meshClusterSwayingPose), and the cut's pixel error. The camera's, and the
    // sun's virtual shadow casters' (whose levels are the camera's). Lianas' clusters by their spans' bounds
    // (meshClusterLianaPose) where their anchors' motions are known: worked out this frame, or still without bones.
    // Terrain patches' clusters by their boxes on the land (meshClusterTerrainPose) once the heights are uploaded.
    const auto clusterViewOf = [&](std::uint32_t view) {
        GpuCameraCull placed = cameraCulling->placedView(frame.frameIndex, view);
        placed.flags |= settings.wind.enabled && settings.wind.sway ? CAMERA_CULL_SWAY : 0u;
        placed.flags |= settings.meshClusterSwayReach ? CAMERA_CULL_SWAY_REACH : 0u;
        placed.flags |= settings.meshClusterLianaBounds && lianaAnchors > 0 && (lianasMoved || !frameBones) ? CAMERA_CULL_LIANA_BOUNDS : 0u;
        placed.flags |= settings.meshClusterTerrainBounds && !description.terrainPatches.empty() && uploadedTerrain != nullptr ? CAMERA_CULL_TERRAIN_BOUNDS : 0u;
        placed.swayFadeEnd = settings.wind.swayFadeEnd;
        placed.levels.pixelError = settings.meshClusterErrorPixels;
        return placed;
    };

    const GpuCameraCull clusterView = cullsClusters ? clusterViewOf(0) : GpuCameraCull{};

    // The camera's frustum for the virtual shadow costs' casters seen or not (4c-v; the casters' own view is their box).
    if (virtualShadowView) {
        virtualShadows->setCameraFrustum(frame.frameIndex, cameraCulling->placedView(frame.frameIndex, 0).frustum);
    }

    // The bones the camera's twigs and clusters are culled by (ROADMAP phase 21 stage 3c-iv-b): this frame's trees and
    // poses, claimed with the frame's stamp (0, nothing posed, before the bones' buffers are made).
    const bool bonesMade = bonePosing->getTrees() != VK_NULL_HANDLE && bonePosing->getPlantTrees() != VK_NULL_HANDLE && bonePosing->getPoses() != VK_NULL_HANDLE;
    const BoneCullBuffers cullBones{
        .plantTrees = bonesMade ? bonePosing->getPlantTrees() : noPlacedRecords.get(),
        .trees = bonesMade ? bonePosing->getTrees() : noPlacedRecords.get(),
        .poses = bonesMade ? bonePosing->getPoses() : noPlacedRecords.get(),
        .twigBindings = frameTwigs && twigDrawing->getTwigBindings() != VK_NULL_HANDLE ? twigDrawing->getTwigBindings() : noPlacedRecords.get(),
        .stamp = bonesMade ? static_cast<std::uint32_t>(frameWind.flags[1]) : 0u,
    };

    // The camera's twigs (render/vulkan/vulkan_twig_drawing.h): after its placed plants and the bones, before its mesh
    // clusters, which take the twigs' regions as groups.
    const bool twigClusters = frameTwigs.has_value() && placedClusters;

    if (twigClusters) {
        beginGpuPass(frame, GpuPass::Twigs);
        const VulkanPlacedDrawing::ClusterInputs placed = placedDrawing->clusterInputs(frame.frameIndex);
        twigDrawing->record(frame.commands, frame.descriptors,
                            VulkanTwigDrawing::PlacedInputs{placed.commands, placed.entries, frames[frame.frameIndex].scene->placedParts.describe(),
                                                            placed.parts, planting->getPlants()},
                            cullBones, clusterView, settings.farLeaves, frame.frameIndex);
        endGpuPass(frame, GpuPass::Twigs);
    }

    /*
    * A view's mesh cluster passes' inputs (the camera's, the sun's virtual shadow casters'): its view (clusterViewOf), its
    * runs the drawing order's (each style's draws, then its placed groups, then the twig regions in twigStyle; -1 none),
    * the frame's tables and draw list, its placed plants (none without), the bones; no twigs, no occlusion.
    */
    const auto meshClusterInputs = [&](const GpuCameraCull& view, const std::optional<VulkanPlacedDrawing::ClusterInputs>& placed, int twigStyle) {
        const VulkanCameraCulling::Outputs culled = cameraCulling->outputs(frame.frameIndex);
        const CullDrawOrder order = meshClusterDrawOrder(cullFrame.drawOrder, static_cast<std::uint32_t>(cullFrame.groups.size()),
                                                         placed ? *placed->order : CullDrawOrder{}, twigStyle);
        VulkanMeshClusterCulling::Inputs inputs;
        inputs.view = view;

        for (std::size_t style = 0; style < cullStyles; ++style) {
            inputs.view.runFirst[style] = order.runFirst[style];
            inputs.view.runCount[style] = order.runCount[style];
        }

        inputs.order = order.order;
        inputs.drawGroups = static_cast<std::uint32_t>(cullFrame.groups.size());
        inputs.groups = culled.groups;
        inputs.commands = culled.mainCommands;
        inputs.records = culled.records;
        inputs.drawList = drawListBuffer;
        inputs.instances = lastingInstances->describe();
        inputs.clusters = meshPool->getClusters();

        if (placed) {
            inputs.placed = VulkanMeshClusterCulling::PlacedInputs{placed->commands, placed->groups, placed->entries,
                                                                   frames[frame.frameIndex].scene->placedParts.describe(), placed->parts, planting->getPlants(),
                                                                   placed->commandFirst};
        }

        inputs.bones = cullBones;
        inputs.lianas = lianaAnchors > 0 ? lianaShapeRecords->get() : VK_NULL_HANDLE;
        inputs.lianaMotions = lianasMoved ? lianaTrees->getMotions() : VK_NULL_HANDLE;

        if (uploadedTerrain != nullptr && !description.terrainPatches.empty()) {
            inputs.terrainPatches = frames[frame.frameIndex].scene->terrainPatches.describe();
            inputs.terrainHeights = terrainHeights.get();
        }

        inputs.pairBound = meshClusterPairBound(cullFrame) + (placed ? placed->pairBound : 0);
        inputs.viewProjection = relativeViewProjection;
        inputs.origin = cameraOrigin;
        return inputs;
    };

    // The camera's mesh clusters culled from its list, its placed plants' and its twigs'.
    if (cullsClusters) {
        beginGpuPass(frame, GpuPass::MeshCull);
        const std::optional<VulkanPlacedDrawing::ClusterInputs> placed =
            placedClusters ? std::optional{placedDrawing->clusterInputs(frame.frameIndex)} : std::nullopt;
        const int twigStyle = twigClusters ? placedDrawing->getTable(frame.frameIndex).twigStyle : -1;
        VulkanMeshClusterCulling::Inputs inputs = meshClusterInputs(clusterView, placed, twigStyle);

        if (twigClusters) {
            inputs.twigs = VulkanMeshClusterCulling::TwigInputs{twigDrawing->getRegions(frame.frameIndex), twigDrawing->getEntries(frame.frameIndex),
                                                                twigDrawing->getTwigs(), twigDrawing->getFarClusters()};
            inputs.pairBound += twigMeshClusterPairBound(twigDrawing->getRoom(frame.frameIndex));
        }

        inputs.occlusion = occludesClusters;
        meshClusterCulling->cull(frame.commands, frame.descriptors, frame.frameIndex, inputs, clusterComparing);
        endGpuPass(frame, GpuPass::MeshCull);

        if (clusterComparing) {
            const std::span<const std::uint32_t> twigBindings = twigClusters ? twigDrawing->getTwigBindingRecords() : std::span<const std::uint32_t>{};
            meshClusterCompares[frame.frameIndex] = MeshClusterCompare{inputs.view, cullFrame.groups, inputs.order, cullFrame.join().records,
                                                                      std::move(clusterCompareInstances), std::move(clusterComparePlacedParts),
                                                                      placedClusters, cullBones.stamp,
                                                                      std::vector<std::uint32_t>(twigBindings.begin(), twigBindings.end()),
                                                                      lianaRecords(description.lianaShapes), {}, description.terrainPatches,
                                                                      description.terrainHeights};
        }
    }

    // The sun's virtual shadow casters' clusters (ROADMAP phase 21 4c-i), from its view's list and placed plants, cut as the
    // camera's (its levels are the camera's), never culled by facing (a shadow view); no twigs (4f), no occlusion.
    if (virtualShadowCullView && cullsClusters) {
        beginGpuPass(frame, GpuPass::VirtualShadowCull);
        const std::optional<VulkanPlacedDrawing::ClusterInputs> placed =
            placedClusters && placedViewNumbers.virtualShadow ? std::optional{placedDrawing->clusterInputs(frame.frameIndex, *placedViewNumbers.virtualShadow)}
                                                              : std::nullopt;
        const VulkanMeshClusterCulling::Inputs inputs = meshClusterInputs(clusterViewOf(*virtualShadowCullView), placed, -1);
        virtualShadowClusters->cull(frame.commands, frame.descriptors, frame.frameIndex, inputs, false);
        endGpuPass(frame, GpuPass::VirtualShadowCull);
    }
    stats.stillCells = description.stillCells;
    stats.stillSlots = description.stillDraws;
    stats.lastingCopiedBytes = lastingCopiedBytes + cameraCulling->getCopiedBytes();
    cullFrameStyles[frame.frameIndex] = cullFrame.styles;
    cullFrameDraws[frame.frameIndex] = description.draws.size();
    cullCompares[frame.frameIndex].reset();

    if (comparing) {
        cullCompares[frame.frameIndex] =
            cpuReferenceLists(description, cullFrame, cullViews, cameraFrustum, cameraLevels, captureViews, shadowDraws, settings.levelOfDetail);
    }

    PassDraws mainPass = cameraCulling->mainDraws(frame.frameIndex, cullFrame, 0);

    // The main pass draws both mesh cluster lists; the prepass the early list with everything else, then (with
    // occlusion) the late list alone once its pyramid is built.
    PassDraws earlyPrepass = mainPass;
    PassDraws latePrepass = mainPass;

    if (drawsClusters) {
        mainPass.meshTasks = meshClusterCulling->getTaskCommands(frame.frameIndex);
        mainPass.meshLists = occludesClusters ? (1u << MESH_CLUSTER_EARLY) | (1u << MESH_CLUSTER_LATE) : 1u << MESH_CLUSTER_EARLY;
        earlyPrepass = mainPass;
        earlyPrepass.meshLists = 1u << MESH_CLUSTER_EARLY;
        latePrepass = mainPass;
        latePrepass.meshLists = 1u << MESH_CLUSTER_LATE;
        latePrepass.meshOnly = true;

        // Far leaves hidden behind the pyramid of what is drawn before them: in the late prepass the early list's depth, in
        // the main pass the whole frame's; never in the early prepass (last frame's depth could hide a leaf seen now).
        if (occludesClusters && settings.farLeafOcclusion) {
            latePrepass.farLeafTest = MESH_CLUSTER_LEAF_TEST_EARLY;
            mainPass.farLeafTest = MESH_CLUSTER_LEAF_TEST_WHOLE;
        }
    }

    for (std::size_t view = 0; view < captureViews.size(); ++view) {
        capturePasses[static_cast<std::size_t>(captureViews[view].capture)] = cameraCulling->mainDraws(frame.frameIndex, cullFrame, static_cast<std::uint32_t>(view + 1));
    }

    for (std::size_t tile = 0; tile < shadowDraws.tiles.size(); ++tile) {
        const std::uint32_t view = firstShadowView + static_cast<std::uint32_t>(tile);
        shadowDraws.tiles[tile].casterDraws = cameraCulling->mainDraws(frame.frameIndex, cullFrame, view);
        shadowDraws.tiles[tile].moverDraws = cameraCulling->motionDraws(frame.frameIndex, cullFrame, view);
    }

    // The ray tracing scene: every draw as an instance, rebuilt from scratch. Only while something traces rays: the light
    // probes, the debug view, the reflection probe's capture, ray-traced reflections, mirrored lights or glass shadows.
    const bool rayDebug = rays && settings.rayDebugView != RayDebugView::Off;

    const bool captureTracesRays = captureProbe && rays;
    const bool reflectionsTraceRays = rays && screenReflections && settings.reflections.rayTraced && reflections->tracesRays();

    if (rayDebug || traceProbes || captureTracesRays || reflectionsTraceRays || mirrorLight || glassShadows) {
        beginGpuPass(frame, GpuPass::RayScene);
        rayTracing->rebuildDeformedMeshes(frame.commands);
        rayTracing->buildScene(frame.commands, frame.frameIndex, rayTracing->packInstances(description.draws));
        endGpuPass(frame, GpuPass::RayScene);
    }

    // The sky's tables and the flat ambient it gives, before anything reads them (the probe rays, the main pass).
    if (air) {
        beginGpuPass(frame, GpuPass::Atmosphere);
        atmosphere->update(frame.commands, frame.descriptors, *air, frames[frame.frameIndex].scene->atmosphere.describe());
        endGpuPass(frame, GpuPass::Atmosphere);
    }

    if (traceProbes) {
        beginGpuPass(frame, GpuPass::Probes);
        const ProbeSceneSets probeSets{bindlessTextures->getSet(), sceneSet, rayTracing->getSceneSet(frame.frameIndex)};
        const std::span<const ProbeEvent> events = illumination.sceneEvents ? std::span<const ProbeEvent>{description.lighting.probeEvents}
                                                                            : std::span<const ProbeEvent>{};
        ddgi->update(frame.commands, frame.descriptors, probeSets, illumination, description.lighting.background, description.frameSeconds,
                     hitLights.fast > 0, !mirrorPairs.empty() && settings.mirroredLights.bounce, events, frame.frameIndex);
        endGpuPass(frame, GpuPass::Probes);
    }

    // The lists feed both clustered shading and its heatmap.
    if (settings.clusteredShading || settings.clusterHeatmap) {
        beginGpuPass(frame, GpuPass::Clusters);
        buildClusterLists(frame, sceneSet);
        endGpuPass(frame, GpuPass::Clusters);
    }

    if (!shadows.tiles.empty()) {
        beginGpuPass(frame, GpuPass::Shadows);
        drawShadows(frame, shadowDraws, sceneSet);

        if (colouredShadows) {
            drawGlassShadows(frame, shadowDraws, sceneSet);
        }

        endGpuPass(frame, GpuPass::Shadows);
    }

    // The fog's grid, lit from this frame's shadows and the clusters' lists, then integrated. The atlas is read by compute
    // for it, then handed back to the fragment shaders.
    if (fog->drawsFog()) {
        beginGpuPass(frame, GpuPass::Fog);
        shadowAtlas.transition(frame.commands, ImageState::DepthComputeRead);
        fog->light(frame.commands, frame.descriptors, bindlessTextures->getSet(), sceneSet);
        shadowAtlas.transition(frame.commands, ImageState::DepthFragmentRead);
        endGpuPass(frame, GpuPass::Fog);
    }

    if (settings.depthPrepass) {
        beginGpuPass(frame, GpuPass::DepthPrepass);
        drawDepthPrepass(frame, earlyPrepass, sceneSet);
        endGpuPass(frame, GpuPass::DepthPrepass);
    }

    // Mesh cluster occlusion's second pass: what last frame's depth hid, tested against this frame's so far and its
    // survivors' depth added; then the whole depth kept for the next frame's first pass.
    if (occludesClusters) {
        beginGpuPass(frame, GpuPass::MeshCullLate);
        meshClusterCulling->cullLate(frame.commands, frame.descriptors, frame.frameIndex, depth);
        endGpuPass(frame, GpuPass::MeshCullLate);
        beginGpuPass(frame, GpuPass::DepthPrepassLate);
        drawDepthPrepass(frame, latePrepass, sceneSet, true);
        endGpuPass(frame, GpuPass::DepthPrepassLate);
        beginGpuPass(frame, GpuPass::OcclusionPyramid);
        meshClusterCulling->keepDepth(frame.commands, frame.descriptors, depth);
        endGpuPass(frame, GpuPass::OcclusionPyramid);
    }

    reflections->forgetColourPyramid();

    if (occlusion) {
        const std::uint32_t noiseFrame = temporal ? static_cast<std::uint32_t>(taaFrame % noiseCycleFrames) : 0;
        // Gathering reads last frame's picture's pyramid, built here for the reflections to use too (aoSampleLevel).
        std::optional<SampledImage> gatherPicture;

        if (gathersLight) {
            beginGpuPass(frame, GpuPass::ColourPyramid);
            reflections->prepareColourPyramid(frame.commands, frame.descriptors, *finishedScene);
            gatherPicture = reflections->sampledColourPyramid();
            endGpuPass(frame, GpuPass::ColourPyramid);
        }

        // The pass, its history, its denoiser and its upsample, each timed apart (the readout's AO, AOHISTORY, AODENOISE
        // and AOUPSAMPLE); at half resolution the record carries the half-size grid and the frame's pick.
        beginGpuPass(frame, GpuPass::AmbientOcclusion);
        ambientOcclusion->occlude(frame.commands, frame.descriptors, bindlessTextures->getSet(), sceneSet, frame.frameIndex, depth, gatherPicture ? &*gatherPicture : nullptr, sampled(*noProbesTexture), sampled(*blueNoiseTexture),
                                  packAmbientOcclusionPass(*inverseViewProjection, relativeViewProjection, reprojection, jitter, sceneSize,
                                                           settings.ambientOcclusion, noiseFrame, gathersLight, occlusionAccumulates),
                                  previousCamera.known);
        endGpuPass(frame, GpuPass::AmbientOcclusion);
        beginGpuPass(frame, GpuPass::AoHistory);
        ambientOcclusion->accumulateHistory(frame.commands, frame.descriptors);
        endGpuPass(frame, GpuPass::AoHistory);
        beginGpuPass(frame, GpuPass::AoDenoise);
        ambientOcclusion->denoise(frame.commands, frame.descriptors, occlusionBlurred);
        endGpuPass(frame, GpuPass::AoDenoise);
        beginGpuPass(frame, GpuPass::AoUpsample);
        ambientOcclusion->upsample(frame.commands, frame.descriptors);
        endGpuPass(frame, GpuPass::AoUpsample);
    }

    if (contact.runs()) {
        beginGpuPass(frame, GpuPass::ContactShadows);
        const Vec3 toSun = contact.sun ? (sunLights.front().direction * -1.0f).normalized() : Vec3{0.0f, 1.0f, 0.0f};
        std::vector<ContactLight> targets;

        for (const ContactLightPick& pick : contact.lights) {
            targets.push_back(contactLightFor(prioritized.lighting, pick, cameraOrigin));
        }

        contactShadows->shade(frame.commands, frame.descriptors, frame.frameIndex, depth, solidMask, sampled(*blueNoiseTexture),
                              packContactShadowPass(relativeViewProjection, *inverseViewProjection, sceneSize, toSun, settings.contactShadows,
                                                    temporal ? static_cast<std::uint32_t>(taaFrame % noiseCycleFrames) : 0, targets, contact.sun));
        endGpuPass(frame, GpuPass::ContactShadows);
    }

    if (virtualShadows->runs()) {
        beginGpuPass(frame, GpuPass::VirtualShadowPages);
        virtualShadows->mark(frame.commands, frame.descriptors, frame.frameIndex, depth);
        endGpuPass(frame, GpuPass::VirtualShadowPages);
    }

    // Their casters drawn into the pages given room (ROADMAP phase 21 4c-ii): the casters' clusters expanded into page
    // pairs, then each pair's cluster drawn into its page's place in the pool, cleared first (every page drawn each frame
    // until 4e), plain casters then cut-outs; the pool left for the main pass's reads. By the depth test into a depth
    // target, or by atomics (4c-iv): the pool cleared to the far depth's word, then drawn with no target at all.
    if (virtualShadowView) {
        beginGpuPass(frame, GpuPass::VirtualShadowDraw);
        virtualShadows->expand(frame.commands, frame.descriptors, frame.frameIndex, virtualShadowClusters->listPassBindings(frame.frameIndex),
                               virtualShadowClusters->getTaskCommands(frame.frameIndex), cullBones.stamp);
        VulkanImage& pool = *virtualShadows->getPool();
        const VkExtent2D poolSize{pool.getDescription().width, pool.getDescription().height};
        const bool atomics = virtualShadows->drawsByAtomics();

        if (atomics) {
            pool.transition(frame.commands, ImageState::TransferDestination, ImageContents::Discard);
            VkClearColorValue far{};
            far.uint32[0] = virtualShadowAtomicDepth(gpuFarDepth);
            VkImageSubresourceRange whole{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(frame.commands, pool.get(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &far, 1, &whole);
            pool.transition(frame.commands, ImageState::FragmentStorage);
            beginRendering(frame.commands, poolSize, nullptr, nullptr);
        }
        else {
            pool.transition(frame.commands, ImageState::DepthTarget, ImageContents::Discard);
            const DepthAttachment poolTarget{pool.getView(), VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE, gpuFarDepth};
            beginRendering(frame.commands, poolSize, nullptr, &poolTarget);
        }

        renderingOpen = true;
        bindScene(frame.commands, *sceneLayout, bindlessTextures->getSet(), sceneSet);

        for (std::uint32_t list = 0; list < VIRTUAL_SHADOW_PAIR_LISTS; ++list) {
            const bool cutOut = list == VIRTUAL_SHADOW_PAIRS_CUT_OUT;
            const VulkanPipeline& pipeline = atomics ? (cutOut ? *virtualShadowAtomicCutOutPagePipeline : *virtualShadowAtomicPagePipeline)
                                                     : (cutOut ? *virtualShadowCutOutPagePipeline : *virtualShadowPagePipeline);
            vkCmdBindPipeline(frame.commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline.get());
            const std::uint32_t drawn[3] = {0, list, MESH_CLUSTER_LEAF_TEST_NONE};
            vkCmdPushConstants(frame.commands, sceneLayout->getPipelineLayout(), VK_SHADER_STAGE_MESH_BIT_EXT, MESH_CLUSTER_PUSH_OFFSET, sizeof(drawn), drawn);
            vkCmdDrawMeshTasksIndirectEXT(frame.commands, virtualShadows->getPairs(frame.frameIndex),
                                          (VIRTUAL_SHADOW_HEADER_TASKS + 3 * list) * sizeof(std::uint32_t), 1, 3 * sizeof(std::uint32_t));
        }

        vkCmdEndRendering(frame.commands);
        renderingOpen = false;
        pool.transition(frame.commands, atomics ? ImageState::FragmentRead : ImageState::DepthFragmentRead);
        endGpuPass(frame, GpuPass::VirtualShadowDraw);
    }

    if (mirrorLight) {
        beginGpuPass(frame, GpuPass::MirroredLights);
        const MirroredLightSets mirrorSets{bindlessTextures->getSet(), sceneSet, rayTracing->getSceneSet(frame.frameIndex)};
        mirroredLights->light(frame.commands, frame.descriptors, frame.frameIndex, depth,
                              packMirroredLightPass(*inverseViewProjection, sceneSize), mirrorSets);
        endGpuPass(frame, GpuPass::MirroredLights);
    }

    const bool measureDepths = settings.shadows.fitCascadesToDepth;
    const bool showProbes = traceProbes && illumination.showProbes;
    beginGpuPass(frame, GpuPass::Main);
    const GpuRayDebugView skyRays = packRayDebugView(camera, RayDebugView::Off, sceneSize.width, sceneSize.height);
    const std::optional<StarrySky>& stars = description.lighting.stars;
    drawMainPass(frame, mainPass, sceneSet, settings.depthPrepass, measureDepths || showProbes || temporal || !transparent.batches.empty(), traceProbes,
                 screenReflections, glassShadows ? rayTracing->getSceneSet(frame.frameIndex) : VK_NULL_HANDLE,
                 description.lighting.background,
                 air ? &skyRays : nullptr, stars ? &*stars : nullptr);
    endGpuPass(frame, GpuPass::Main);

    // The far leaves the main pass and the late prepass tested and hid, for F4 (with occlusion: the tally is cleared at cull).
    if (occludesClusters) {
        meshClusterCulling->readLeafTally(frame.commands, frame.frameIndex);
    }

    if (showProbes) {
        beginGpuPass(frame, GpuPass::ProbeBalls);
        drawProbeBalls(frame, sceneSet, illumination.shownProbeCascade);
        endGpuPass(frame, GpuPass::ProbeBalls);
    }

    if (rayDebug) {
        beginGpuPass(frame, GpuPass::RayDebug);
        drawRayDebugView(frame, sceneSet, camera, settings.rayDebugView);
        endGpuPass(frame, GpuPass::RayDebug);
    }

    // The surfaces this frame shows, for fitting a later frame's cascades: the CPU reads them once this frame is done.
    if (measureDepths) {
        beginGpuPass(frame, GpuPass::DepthRange);
        depthRange->measure(frame.commands, frame.descriptors, frame.frameIndex, depth);
        endGpuPass(frame, GpuPass::DepthRange);
    }

    // The reflection probe, captured where the camera is this frame.
    if (captureProbe) {
        beginGpuPass(frame, GpuPass::ReflectionProbe);
        drawProbeCapture(frame, probeStep, capturePasses, sceneSet, traceProbes, captureTracesRays, probeFar, description.lighting.background,
                         air.has_value());
        probeNextFace = probeStep.nextFace;
        endGpuPass(frame, GpuPass::ReflectionProbe);
    }

    // A flat mirror's picture, drawn where the probe is.
    if (mirror) {
        beginGpuPass(frame, GpuPass::PlanarReflection);
        const RenderSize size = planarReflection->getSize();
        drawPlanarReflection(frame, capturePasses[cubeFaceCount], sceneSet, traceProbes, captureTracesRays, mirrorViewProjection,
                             planarClipPlane(planeRelativeTo(*mirror, cameraOrigin)), reflectAcrossPlane(Vec3{}, planeRelativeTo(*mirror, cameraOrigin)),
                             mirroredRays(packRayDebugView(camera, RayDebugView::Off, size.width, size.height), *mirror), description.lighting.background, air.has_value());

        // How far the mirror shows, for fitting a later frame's mirror cascades, as the screen's depths are measured.
        if (measureDepths) {
            mirrorDepthRange->measure(frame.commands, frame.descriptors, frame.frameIndex, planarReflection->getDepth());
        }

        endGpuPass(frame, GpuPass::PlanarReflection);
    }

    // The reflections, into the scene image before it is smoothed: the probe's, and the screen's from last frame's
    // finished picture (still what finishedScene points at), which there is none of on the first frame, after a
    // resize, or after a frame without anti-aliasing.
    const bool screenSpace = settings.reflections.screenSpace && previousPictureUsable && previousCamera.known;
    const bool probeReady = captureProbe && reflectionProbe->hasCapture();

    if (screenReflections && (screenSpace || probeReady || reflectionsTraceRays || mirror) && inverseViewProjection) {
        beginGpuPass(frame, GpuPass::Reflections);
        ReflectionPassFrame passFrame{reflections->getPyramidLevels(), screenSpace, probeReady ? reflectionProbe->getLevels() : 0u,
                                      probeReady ? reflectionProbe->getOrigin() - cameraOrigin : Vec3{}, reflectionProbe->getSize(),
                                      reflectionProbe->getDistanceLevels(), description.lighting.background};

        if (mirror) {
            const MirrorPlane fromCamera = planeRelativeTo(*mirror, cameraOrigin);
            passFrame.planar = true;
            passFrame.planarNormal = fromCamera.normal;
            passFrame.planarOffset = fromCamera.offset;
            passFrame.planarLevels = planarReflection->getLevels();
        }

        const GpuReflectionPass pass = packReflectionPass(relativeViewProjection, *inverseViewProjection, reprojection, sceneSize, jitter,
                                                          settings.reflections, passFrame);
        const ReflectionRaySets raySets = reflectionsTraceRays
                                              ? ReflectionRaySets{bindlessTextures->getSet(), sceneSet, rayTracing->getSceneSet(frame.frameIndex)}
                                              : ReflectionRaySets{};
        reflections->reflect(frame.commands, frame.descriptors, frame.frameIndex, sceneColour, depth, taa->getVelocity(),
                             screenSpace ? finishedScene : nullptr, *reflectionProbe, planarReflection->getPicture(), mirror.has_value(), pass,
                             reflectionsTraceRays ? &raySets : nullptr);
        endGpuPass(frame, GpuPass::Reflections);
    }

    // The picture with its reflections seen through the fog, before the glass, which applies the fog to itself (and
    // refracts the fogged picture).
    if (fog->drawsFog() && inverseViewProjection) {
        beginGpuPass(frame, GpuPass::FogApply);
        fog->apply(frame.commands, frame.descriptors, bindlessTextures->getSet(), sceneSet, sceneColour, depth,
                   packFogPicturePass(*inverseViewProjection, sceneSize, settings.fog.farShadowSteps, static_cast<int>(taaFrame % noiseCycleFrames)));
        endGpuPass(frame, GpuPass::FogApply);
    }

    // The beacons over the fogged picture, each fogged at its own point, before the glass (which then refracts them).
    if (!description.lighting.beacons.empty()) {
        beginGpuPass(frame, GpuPass::Beacons);
        drawBeacons(frame, description.lighting.beacons, sceneSet);
        endGpuPass(frame, GpuPass::Beacons);
    }

    // Glass and blended surfaces over the picture with its reflections, before it is smoothed. The picture before them
    // is kept first (with its blurred levels and distances), which refracting glass reads; with anti-aliasing it is
    // compared with the one after (the reactive mask, all timed with the glass), so the anti-aliasing trusts its history
    // less where they changed it; without them, or with the mask off, the mask says nothing.
    const bool measureReactive = temporal && settings.transparency.reactiveMask && !transparent.batches.empty();

    if (!transparent.batches.empty()) {
        beginGpuPass(frame, GpuPass::Transparent);
        opaquePicture->keep(frame.commands, frame.descriptors, sceneColour, depth,
                            packOpaquePicturePass(inverseViewProjection ? *inverseViewProjection : Mat4::identity(), sceneSize));
        const TransparentRefraction refraction{settings.transparency.refraction && inverseViewProjection.has_value(),
                                               pixelsPerRadian(static_cast<float>(sceneSize.height), camera.getVerticalFov()), opaquePicture->getLevels()};
        drawTransparent(frame, transparent, sceneSet, traceProbes, probeReady, refraction);

        if (measureReactive) {
            reactiveMask->measure(frame.commands, frame.descriptors, opaquePicture->getImage(), sceneColour,
                                  packReactivePass(sceneSize, settings.transparency));
        }

        endGpuPass(frame, GpuPass::Transparent);
    }

    if (temporal && !measureReactive) {
        reactiveMask->clear(frame.commands);
    }

    // Motion blur needs this frame's motion: the velocity image (drawn only with anti-aliasing) and a known last camera.
    const bool blursMotion = settings.camera.motionBlur && temporal && previousCamera.known;

    // The picture smoothed over frames (and upscaled), before anything reads it: by FSR or DLSS when one is the upscaler,
    // after the camera motion pass gives every pixel a motion, else by the engine's own resolve. Each drops its history
    // while another draws, and all start afresh when temporal anti-aliasing is switched on again. All are timed as AA.
    if (temporal) {
        beginGpuPass(frame, GpuPass::AntiAliasing);
        bool upscaledByFsr = false;
        bool upscaledByDlss = false;

        if (frameUpscaler != Upscaler::Taa) {
            taa->fillCameraMotion(frame.commands, frame.descriptors, depth, packMotionFillPass(reprojection, sceneSize));
        }

        if (frameUpscaler == Upscaler::Fsr) {
            const FsrFrameInputs inputs = makeFsrFrameInputs(sceneSize, frameWidth, frameHeight, jitter, description.frameSeconds,
                                                             camera.getNearPlane(), camera.getFarPlane(), camera.getVerticalFov(),
                                                             !fsrHistory || !previousCamera.known, settings.upscaling);
            upscaledByFsr = fsr->dispatch(frame.commands, sceneColour, depth, taa->getVelocity(), reactiveMask->getMask(), inputs);
        } else if (frameUpscaler == Upscaler::Dlss) {
            const DlssCamera lens{cameraOrigin, camera.getUp(), camera.getRight(), camera.getForward(), camera.getNearPlane(),
                                  camera.getFarPlane(), camera.getVerticalFov(), camera.getAspectRatio()};
            const DlssFrameInputs inputs = makeDlssFrameInputs(sceneSize, frameWidth, frameHeight, jitter, toGpuDepthRange(camera.getProjectionMatrix()),
                                                               reprojection, lens, !dlssHistory || !previousCamera.known, settings.upscaling.dlssModel);
            upscaledByDlss = dlss->dispatch(frame.commands, sceneColour, depth, taa->getVelocity(), reactiveMask->getMask(), inputs,
                                            nearestUpscalingMode(settings.upscaling.renderScale), static_cast<std::uint32_t>(taaFrame));
        }

        if (upscaledByFsr) {
            taa->forgetHistory();
            finishedScene = &fsr->getOutput();
        } else if (upscaledByDlss) {
            taa->forgetHistory();
            finishedScene = &dlss->getOutput();
        } else {
            frameUpscaler = Upscaler::Taa;
            taa->resolve(frame.commands, frame.descriptors, sceneColour, depth, reactiveMask->getMask(),
                         packTaaPass(reprojection, frameWidth, frameHeight, sceneSize, jitter, antiAliasing, previousCamera.known));
            finishedScene = &taa->getResult();
        }

        endGpuPass(frame, GpuPass::AntiAliasing);
        fsrHistory = upscaledByFsr;
        dlssHistory = upscaledByDlss;
        previousCamera = PreviousCamera{motionViewProjection, cameraOrigin, true};
        previousPictureUsable = true;
        ++taaFrame;
    } else {
        taa->forgetHistory();
        fsrHistory = false;
        dlssHistory = false;
        previousCamera.known = false;
        previousPictureUsable = false;
        finishedScene = &sceneColour;
    }

    stats.upscaler = frameUpscaler;
    stats.renderScale = appliedRenderScale(settings.upscaling);
    stats.outputWidth = frameWidth;
    stats.outputHeight = frameHeight;
    shownScene = finishedScene;

    // Depth of field (render/gpu/depth_of_field.h) on the finished picture, into a copy the passes below read instead,
    // its focus snapping when it starts afresh (the first frame, or switched on again) and on every frame a capture
    // draws; its images made the first time and on a resize (waiting for the GPU then, which may still read the old).
    if (settings.camera.depthOfField && inverseViewProjection) {
        const RenderSize output{frameWidth, frameHeight};

        if (!depthOfField->fits(output)) {
            device.waitIdle();
            depthOfField->ensureSize(output);
        }

        beginGpuPass(frame, GpuPass::DepthOfField);
        shownScene = &depthOfField->blur(frame.commands, frame.descriptors, frame.frameIndex, *finishedScene, depth,
                                         packDepthOfFieldPass(*inverseViewProjection, sceneSize, output, camera.getVerticalFov(), settings.camera,
                                                              description.frameSeconds, depthOfFieldFresh || capturing));
        endGpuPass(frame, GpuPass::DepthOfField);
        depthOfFieldFresh = false;
    } else {
        depthOfFieldFresh = true;
    }

    // Motion blur (render/gpu/motion_blur.h) on the picture so far (after depth of field: the lens forms the picture
    // the shutter then smears), into a copy the passes below read instead; its images made the first time and on a
    // resize (waiting for the GPU then, which may still read the old ones).
    if (blursMotion) {
        const RenderSize output{frameWidth, frameHeight};

        if (!motionBlur->fits(output)) {
            device.waitIdle();
            motionBlur->ensureSize(output);
        }

        beginGpuPass(frame, GpuPass::MotionBlur);
        shownScene = &motionBlur->blur(frame.commands, frame.descriptors, frame.frameIndex, *shownScene, taa->getVelocity(), depth,
                                       packMotionBlurPass(*inverseViewProjection, reprojection, sceneSize, output, settings.camera));
        endGpuPass(frame, GpuPass::MotionBlur);
    }

    // The eye adapts to the finished scene image (before bloom, which only spreads its light), for this frame's tone
    // mapping. Switched off, it starts afresh when switched on again.
    if (settings.toneMapping.eyeAdaptation) {
        beginGpuPass(frame, GpuPass::EyeAdaptation);
        eyeAdaptation->adapt(frame.commands, frame.descriptors, frame.frameIndex, *shownScene, settings.toneMapping, description.frameSeconds,
                             eyeAdaptationFresh || capturing);
        endGpuPass(frame, GpuPass::EyeAdaptation);
        eyeAdaptationFresh = false;
        stats.eyeAdaptation = lastEyeAdaptation;
    } else {
        eyeAdaptationFresh = true;
        lastEyeAdaptation.reset();
    }

    // The scattered light, from the finished scene image, before tone mapping mixes it in.
    beginGpuPass(frame, GpuPass::Bloom);
    const BloomComposite bloomMix = bloom->draw(frame, *shownScene, frameWidth, frameHeight, settings.bloom);
    endGpuPass(frame, GpuPass::Bloom);
    return bloomMix;
}
