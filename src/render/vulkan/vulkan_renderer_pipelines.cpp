#include "render/vulkan/vulkan_renderer.h"
#include "render/gpu/depth_prepass.h"
#include "render/gpu/material_shared.h"
#include "render/vulkan/descriptor_helpers.h"
#include "render/vulkan/vulkan_check.h"
#include "render/vulkan/vulkan_renderer_parts.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
    // The most textures the bindless array holds (see createSceneLayout).
    constexpr std::uint32_t maxBindlessTextures = 16384;

    // The mesh vertex as triangle.vert reads it: position, normal, texture coordinates and tangent.
    VertexLayout meshVertices() {
        VertexLayout layout;
        layout.stride = sizeof(MeshVertex);
        layout.attributes = {
            {0, 0, VK_FORMAT_R32G32B32_SFLOAT, static_cast<std::uint32_t>(offsetof(MeshVertex, position))},
            {1, 0, VK_FORMAT_R32G32B32_SFLOAT, static_cast<std::uint32_t>(offsetof(MeshVertex, normal))},
            {2, 0, VK_FORMAT_R32G32_SFLOAT, static_cast<std::uint32_t>(offsetof(MeshVertex, uv))},
            {3, 0, VK_FORMAT_R32G32B32A32_SFLOAT, static_cast<std::uint32_t>(offsetof(MeshVertex, tangent))},
        };
        return layout;
    }

    VkCompareOp vulkanCompare(DepthCompare compare) {
        switch (compare) {
        case DepthCompare::Greater:
            return VK_COMPARE_OP_GREATER;
        case DepthCompare::Equal:
            return VK_COMPARE_OP_EQUAL;
        }

        throw std::invalid_argument("vulkanCompare: not a depth test");
    }

    void setDepthState(PipelineDescription& description, DepthState state) {
        description.depthTest = true;
        description.depthWrite = state.write;
        description.depthCompare = vulkanCompare(state.compare);
    }

    /*
    * The reflection probe's capture: the main pass's vertex shader taking each face's view-projection from push constants,
    * a capture fragment shader (every light, no surfaces), sampling the light probes or not, its own depth (no prepass), and
    * front faces culled, since the cube's faces are mirror images and turn every triangle round (reflection_probe.h).
    * Its cut-out variant throws away the holes. The cull mode is set while drawing (double-sided batches cull nothing).
    */
    PipelineDescription capturePipeline(bool probes, bool cutOut, const char* fragmentShader, VkPipelineLayout layout) {
        PipelineDescription capture;
        capture.vertexShader = "assets/shaders/triangle.vert.spv";
        capture.fragmentShader = fragmentShader;
        capture.sharedLayout = layout;
        capture.vertices = meshVertices();
        capture.cullMode = VK_CULL_MODE_FRONT_BIT;
        capture.dynamicCullMode = true;
        capture.colourFormat = sceneColourFormat;
        capture.depthFormat = depthFormat;
        setDepthState(capture, mainPassDepthState(false));
        capture.vertexConstants = {1u};
        capture.fragmentConstants = {probes ? 1u : 0u};

        if (cutOut) {
            capture.fragmentConstants.push_back(1u); // MATERIAL_CUT_OUT_CONSTANT
        }

        return capture;
    }

    // The fragment constants above are given by number: the probes' first, then the cut-outs'.
    static_assert(DDGI_SAMPLE_PROBES_CONSTANT == 0 && MATERIAL_CUT_OUT_CONSTANT == 1, "the fragment constants' numbers changed");

    // The main pass's description (createPipelines), which its variants, the prepass and glass start from.
    PipelineDescription mainPassPipeline(VkPipelineLayout layout, VkFormat colourFormat, VkFormat depthFormat) {
        PipelineDescription main;
        main.vertexShader = "assets/shaders/triangle.vert.spv";
        main.fragmentShader = "assets/shaders/triangle.frag.spv";
        main.sharedLayout = layout;
        main.vertices = meshVertices();
        main.cullMode = VK_CULL_MODE_BACK_BIT;
        main.dynamicCullMode = true;
        main.colourFormat = colourFormat;
        main.depthFormat = depthFormat;
        setDepthState(main, mainPassDepthState(false));
        return main;
    }

    /*
    * A camera pass pipeline's twin drawing mesh clusters (render/gpu/mesh_cluster_culling.h): the mesh shader of its
    * vertex shader (triangle.mesh, or triangle_motion.mesh with the motion vectors), which makes its own vertices, so no
    * vertex input; everything else the same.
    */
    PipelineDescription meshTwin(PipelineDescription description) {
        const bool motion = std::string{description.vertexShader} == "assets/shaders/triangle_motion.vert.spv";
        description.vertexShader = motion ? "assets/shaders/triangle_motion.mesh.spv" : "assets/shaders/triangle.mesh.spv";
        description.meshShader = true;
        description.vertices = VertexLayout{};
        return description;
    }
}

/*
* Room for 16,384 textures (or the GPU's limit, if lower): the demo loads a few dozen, so a level with hundreds of
* materials still fits. Empty slots cost only their descriptors (a few dozen bytes each).
*/
void VulkanRenderer::createSceneLayout() {
    bindlessTextures = std::make_unique<BindlessTextures>(device, maxBindlessTextures);
    sceneLayout = std::make_unique<SceneLayout>(device.getDevice(), bindlessTextures->getLayout(), device.supportsMeshShaders());
}

/*
* The main pass: back faces culled (counter-clockwise is the front, as SDL_GPU set it with its flipped viewport), depth
* tested and written with GREATER (reversed-Z: nearer is larger), or after the depth prepass tested EQUAL and not
* written. The prepass is the main pass's vertex shader with no fragment shader and no colour target, so its depths
* match the main pass's bit for bit (render/gpu/depth_prepass.h). The shadow pass draws depth only, both sides of every
* triangle so open meshes still cast shadows, with no depth bias (the shader's normal offset handles acne). The tile
* reset draws the full-screen triangle at the far depth with a test that always passes, overwriting one tile.
*/
void VulkanRenderer::createPipelines() {
    // Everything from the scene's sets.
    const PipelineDescription main = mainPassPipeline(sceneLayout->getPipelineLayout(), sceneColourFormat, depthFormat);
    createMainPipelines(false, sceneLayout->getPipelineLayout());

    for (bool probes : {false, true}) {
        for (bool cutOut : {false, true}) {
            capturePipelines[capturePipelineIndex(probes, cutOut, false)] = std::make_unique<VulkanPipeline>(
                device, layouts, capturePipeline(probes, cutOut, "assets/shaders/probe_capture.frag.spv", sceneLayout->getPipelineLayout()));
        }
    }

    // The prepass also marks where a cut-out is nearest in the solid mask (contact shadows pass over those pixels): the
    // solid draws, without a fragment shader, leave it as cleared (solid); the cut-outs, drawn last, write 0.
    PipelineDescription prepass = main;
    prepass.fragmentShader = nullptr;
    prepass.colourFormat = solidMaskFormat;
    prepass.extraColourFormats.clear();
    prepass.blend = BlendMode::None;
    prepass.colourWrites = false;
    setDepthState(prepass, prepassDepthState());
    depthPrepassPipeline = std::make_unique<VulkanPipeline>(device, layouts, prepass);

    // Cut-outs' depth needs their holes thrown away (cut_out.frag), so they have a fragment shader; nothing else does.
    PipelineDescription prepassCutOut = prepass;
    prepassCutOut.fragmentShader = "assets/shaders/cut_out_prepass.frag.spv";
    prepassCutOut.colourWrites = true;
    depthPrepassCutOutPipeline = std::make_unique<VulkanPipeline>(device, layouts, prepassCutOut);

    if (device.supportsMeshShaders()) {
        depthPrepassMeshPipeline = std::make_unique<VulkanPipeline>(device, layouts, meshTwin(prepass));
        depthPrepassCutOutMeshPipeline = std::make_unique<VulkanPipeline>(device, layouts, meshTwin(prepassCutOut));
    }

    PipelineDescription shadow;
    shadow.vertexShader = "assets/shaders/shadow.vert.spv";
    shadow.fragmentShader = "assets/shaders/shadow.frag.spv";
    shadow.sharedLayout = sceneLayout->getPipelineLayout();
    shadow.vertices.stride = sizeof(MeshVertex);
    shadow.vertices.attributes = {{0, 0, VK_FORMAT_R32G32B32_SFLOAT, static_cast<std::uint32_t>(offsetof(MeshVertex, position))}};
    shadow.depthFormat = depthFormat;
    shadow.depthTest = true;
    shadow.depthWrite = true;
    shadow.depthCompare = VK_COMPARE_OP_GREATER;
    shadow.dynamicCullMode = true;
    shadowPipeline = std::make_unique<VulkanPipeline>(device, layouts, shadow);

    // Cut-outs cast shadows only where they are solid: their texture coordinates and material go to cut_out.frag.
    PipelineDescription shadowCutOut = shadow;
    shadowCutOut.vertexShader = "assets/shaders/shadow_cut_out.vert.spv";
    shadowCutOut.fragmentShader = "assets/shaders/cut_out.frag.spv";
    shadowCutOut.vertices.attributes.push_back({2, 0, VK_FORMAT_R32G32_SFLOAT, static_cast<std::uint32_t>(offsetof(MeshVertex, uv))});
    shadowCutOutPipeline = std::make_unique<VulkanPipeline>(device, layouts, shadowCutOut);

    // The sun's virtual shadow pages (ROADMAP phase 21 4c-ii): page pairs drawn by mesh shaders into the pool's depth as
    // the shadow pass draws, both sides, GREATER, clamped as every pipeline; plain casters with no fragment shader,
    // cut-outs through the prepass's own test (their holes, impostors' cards, fading levels).
    if (device.supportsMeshShaders()) {
        PipelineDescription pages = shadow;
        pages.vertexShader = "assets/shaders/virtual_shadow_draw.mesh.spv";
        pages.fragmentShader = nullptr;
        pages.meshShader = true;
        pages.vertices = VertexLayout{};
        pages.dynamicCullMode = false;
        pages.cullMode = VK_CULL_MODE_NONE;
        virtualShadowPagePipeline = std::make_unique<VulkanPipeline>(device, layouts, pages);
        PipelineDescription pagesCutOut = pages;
        pagesCutOut.fragmentShader = "assets/shaders/virtual_shadow_cut_out.frag.spv";
        virtualShadowCutOutPagePipeline = std::make_unique<VulkanPipeline>(device, layouts, pagesCutOut);

        // Drawn by atomics (4c-iv): no depth target, every fragment's depth kept by imageAtomicMax; the cut-outs' test
        // behind the shader's constant.
        if (device.supportsFragmentAtomics()) {
            PipelineDescription atomic = pages;
            atomic.fragmentShader = "assets/shaders/virtual_shadow_atomic.frag.spv";
            atomic.depthFormat = VK_FORMAT_UNDEFINED;
            atomic.depthTest = false;
            atomic.depthWrite = false;
            atomic.depthCompare = VK_COMPARE_OP_ALWAYS;
            atomic.fragmentConstants = {0};
            virtualShadowAtomicPagePipeline = std::make_unique<VulkanPipeline>(device, layouts, atomic);
            atomic.fragmentConstants = {1};
            virtualShadowAtomicCutOutPagePipeline = std::make_unique<VulkanPipeline>(device, layouts, atomic);
        }
    }

    PipelineDescription reset = shadow;
    reset.dynamicCullMode = false;
    reset.vertexShader = "assets/shaders/fullscreen_triangle.vert.spv";
    reset.vertices = {};
    reset.depthCompare = VK_COMPARE_OP_ALWAYS;
    shadowClearPipeline = std::make_unique<VulkanPipeline>(device, layouts, reset);

    // The coloured shadow maps' glass (render/gpu/transparency.h): no depth target (glass hidden behind something solid
    // is thrown away against the atlas's depth instead), each pane's share multiplied into the tint and its depth's
    // nearest (largest, reversed-Z) kept, both sides drawn (the shader decides which faces count, as rays do). Only on
    // GPUs whose colour targets can blend each their own way.
    if (device.supportsIndependentBlending()) {
        PipelineDescription glass;
        glass.vertexShader = "assets/shaders/glass_shadow.vert.spv";
        glass.fragmentShader = "assets/shaders/glass_shadow.frag.spv";
        glass.sharedLayout = sceneLayout->getPipelineLayout();
        glass.vertices = shadowCutOut.vertices;
        glass.vertices.attributes.push_back({1, 0, VK_FORMAT_R32G32B32_SFLOAT, static_cast<std::uint32_t>(offsetof(MeshVertex, normal))});
        glass.dynamicCullMode = true;
        glass.colourFormat = glassTintFormat;
        glass.blend = BlendMode::Multiply;
        glass.extraColourFormats = {glassDepthFormat};
        glass.extraBlends = {BlendMode::Maximum};
        glassShadowPipeline = std::make_unique<VulkanPipeline>(device, layouts, glass);
    }

    /*
    * Glass and blended surfaces: the main pass's vertex shader and shading (triangle_transparent.frag), its depth tested
    * (GREATER, reversed-Z) but not written, blended over the picture: picture = light added + transmittance x picture,
    * the transmittance the shader's second colour (dual-source blending), or on GPUs without it a grey share in alpha.
    * Back or front faces culled as each draw says. The layout keeps the scene's sets and adds set 2, the reflection
    * probe's light and the picture before the glass, with the vertex shader's push constants and then GpuTransparentView.
    */
    transparentSetLayout = createUniformLayout(device.getDevice(), VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2, VK_SHADER_STAGE_FRAGMENT_BIT,
                                               "Transparent set layout creation failed");
    const std::array<VkDescriptorSetLayout, 3> transparentSets{bindlessTextures->getLayout(), sceneLayout->getFrameLayout(), transparentSetLayout.get()};
    transparentLayout = createPipelineLayout(device.getDevice(), transparentSets, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                             "Transparent layout creation failed", transparentViewOffset + sizeof(GpuTransparentView));

    const bool dualSource = device.supportsDualSourceBlending();
    PipelineDescription transparent = main;
    transparent.fragmentShader = dualSource ? "assets/shaders/triangle_transparent.frag.spv" : "assets/shaders/triangle_transparent_grey.frag.spv";
    transparent.sharedLayout = transparentLayout.get();
    transparent.depthWrite = false;
    transparent.depthCompare = VK_COMPARE_OP_GREATER;
    transparent.blend = dualSource ? BlendMode::DualSourceTransmittance : BlendMode::PremultipliedAlpha;

    for (bool probes : {false, true}) {
        transparent.fragmentConstants = {probes ? 1u : 0u};
        transparentPipelines[probes ? 1 : 0] = std::make_unique<VulkanPipeline>(device, layouts, transparent);
    }

    ComputePipelineDescription clusterLights;
    clusterLights.shader = "assets/shaders/cluster_lights.comp.spv";
    clusterLights.sharedLayout = sceneLayout->getPipelineLayout(); // the frame's lights and grid, as the main pass reads them
    clusterLightsPipeline = std::make_unique<ComputePipeline>(device, clusterLights);
}

/*
* Each combination: after the prepass or not, sampling the light probes (for frames that have them) or not, writing the
* reflection surfaces (their own targets and shader, triangle_surfaces.frag) or not, and without the prepass drawing
* cut-outs or not. A pipeline without probes, reflections or cut-outs is the plain shader with no constants, as before
* they existed. The glass ray pipelines are the same with the shaders that also trace glass (triangle_rays.frag,
* triangle_surfaces_rays.frag), in a layout with the ray tracing set.
*/
void VulkanRenderer::createMainPipelines(bool glassRays, VkPipelineLayout layout) {
    const PipelineDescription main = mainPassPipeline(layout, sceneColourFormat, depthFormat);

    for (bool afterPrepass : {false, true}) {
        for (bool probes : {false, true}) {
            for (bool surfaces : {false, true}) {
                for (bool cutOut : {false, true}) {
                    if (cutOut && afterPrepass) {
                        continue;
                    }

                    PipelineDescription variant = main;
                    setDepthState(variant, mainPassDepthState(afterPrepass));

                    // The motion vectors (triangle_motion.vert): last frame's shapes at vertex binding 1, the velocity
                    // image the first target after the scene image, before the reflection surfaces.
                    variant.vertexShader = "assets/shaders/triangle_motion.vert.spv";
                    variant.vertices.attributes.push_back({4, 1, VK_FORMAT_R32G32B32_SFLOAT, static_cast<std::uint32_t>(offsetof(MeshVertex, position))});
                    variant.extraColourFormats = {taaVelocityFormat};

                    if (glassRays) {
                        variant.fragmentShader = "assets/shaders/triangle_rays.frag.spv";
                    }

                    if (surfaces) {
                        variant.fragmentShader = glassRays ? "assets/shaders/triangle_surfaces_rays.frag.spv" : "assets/shaders/triangle_surfaces.frag.spv";
                        const std::vector<VkFormat> surfaceFormats = reflections->surfaceFormats();
                        variant.extraColourFormats.insert(variant.extraColourFormats.end(), surfaceFormats.begin(), surfaceFormats.end());
                    }

                    if (probes || cutOut) {
                        variant.fragmentConstants = {probes ? 1u : 0u};
                    }

                    if (cutOut) {
                        variant.fragmentConstants.push_back(1u); // MATERIAL_CUT_OUT_CONSTANT
                    }

                    const std::size_t index = mainPipelineIndex(afterPrepass, probes, surfaces, cutOut, glassRays);
                    mainPipelines[index] = std::make_unique<VulkanPipeline>(device, layouts, variant);

                    if (device.supportsMeshShaders()) {
                        mainMeshPipelines[index] = std::make_unique<VulkanPipeline>(device, layouts, meshTwin(variant));
                    }
                }
            }
        }
    }
}

/*
* Ray tracing, when the GPU has ray queries: the acceleration structures, and the debug view's pipeline, the full-screen
* triangle with ray_debug.frag, whose layout is the scene's two sets (textures, the frame's instances and materials),
* then the ray tracing set, and its camera as fragment push constants.
*/
void VulkanRenderer::createRayTracing() {
    if (!device.supportsRayQueries()) {
        return;
    }

    rayTracing = std::make_unique<VulkanRayTracing>(device, framesInFlight);

    const std::array<VkDescriptorSetLayout, 3> sets{bindlessTextures->getLayout(), sceneLayout->getFrameLayout(), rayTracing->getSetLayout()};
    const VkPushConstantRange camera{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(GpuRayDebugView)};

    VkPipelineLayoutCreateInfo layoutInfo{};
    layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layoutInfo.setLayoutCount = static_cast<std::uint32_t>(sets.size());
    layoutInfo.pSetLayouts = sets.data();
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &camera;

    VkPipelineLayout created = VK_NULL_HANDLE;
    vulkanCheck(vkCreatePipelineLayout(device.getDevice(), &layoutInfo, nullptr, &created), "Ray debug view layout creation failed");
    rayDebugLayout = OwnedHandle<VkPipelineLayout>{device.getDevice(), created, vkDestroyPipelineLayout};

    PipelineDescription description;
    description.vertexShader = "assets/shaders/fullscreen_triangle.vert.spv";
    description.fragmentShader = "assets/shaders/ray_debug.frag.spv";
    description.sharedLayout = rayDebugLayout.get();
    description.colourFormat = sceneColourFormat;
    rayDebugPipeline = std::make_unique<VulkanPipeline>(device, layouts, description);

    // Reflections tracing each mirror ray, reading the scene's sets and the ray tracing set before their own.
    reflections->enableRayTracing(bindlessTextures->getLayout(), sceneLayout->getFrameLayout(), rayTracing->getSetLayout());

    // Lights reflected off mirrors, found by rays from what the depth prepass drew, before the main pass shades them.
    mirroredLights = std::make_unique<VulkanMirroredLights>(device, nearestSampler.get(), bindlessTextures->getLayout(), sceneLayout->getFrameLayout(),
                                                            rayTracing->getSetLayout(), framesInFlight);

    // The reflection probe's capture tracing the sun's shadow past its cascades, and the main pass tinting shadowed
    // lights through glass: the scene's sets and the ray tracing set, and the scene's push constants (each face's
    // view-projection; the main pass pushes none).
    // With mesh shaders, the main pass's mesh clusters push their style after it (render/vulkan/scene_layout.h).
    const std::array<VkPushConstantRange, 2> faceView{
        VkPushConstantRange{VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(GpuCaptureView)},
        VkPushConstantRange{VK_SHADER_STAGE_MESH_BIT_EXT, MESH_CLUSTER_PUSH_OFFSET, MESH_CLUSTER_PUSH_BYTES},
    };
    VkPipelineLayoutCreateInfo raysLayoutInfo = layoutInfo;
    raysLayoutInfo.pushConstantRangeCount = device.supportsMeshShaders() ? 2u : 1u;
    raysLayoutInfo.pPushConstantRanges = faceView.data();
    VkPipelineLayout createdRays = VK_NULL_HANDLE;
    vulkanCheck(vkCreatePipelineLayout(device.getDevice(), &raysLayoutInfo, nullptr, &createdRays), "Scene rays layout creation failed");
    sceneRaysLayout = OwnedHandle<VkPipelineLayout>{device.getDevice(), createdRays, vkDestroyPipelineLayout};

    for (bool probes : {false, true}) {
        for (bool cutOut : {false, true}) {
            capturePipelines[capturePipelineIndex(probes, cutOut, true)] = std::make_unique<VulkanPipeline>(
                device, layouts, capturePipeline(probes, cutOut, "assets/shaders/probe_capture_rays.frag.spv", sceneRaysLayout.get()));
        }
    }

    createMainPipelines(true, sceneRaysLayout.get());

    // The light probes write their atlases from compute; every GPU with ray queries can, but it is checked anyway.
    const VkFormatFeatureFlags2 atlasUse = VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT;

    if (device.supportsFormat(VK_FORMAT_R16G16B16A16_SFLOAT, atlasUse) && device.supportsFormat(VK_FORMAT_R16G16_SFLOAT, atlasUse)) {
        ddgi = std::make_unique<VulkanDdgi>(device, layouts, bindlessTextures->getLayout(), sceneLayout->getFrameLayout(), rayTracing->getSetLayout(),
                                            linearSampler.get(), sceneColourFormat, depthFormat);
    }
}

// The pipelines that draw into the screen image are built for its format, which changes with HDR output.
void VulkanRenderer::createScreenPipelines(VkFormat format) {
    if (format == screenFormat && toneMapPipeline) {
        return;
    }

    toneMapPipeline = createToneMapPipeline(format);
    debugLines->setTargetFormat(format);
    overlay->setTargetFormat(format);
    screenFormat = format;
}

std::unique_ptr<VulkanPipeline> VulkanRenderer::createToneMapPipeline(VkFormat format) {
    PipelineDescription description;
    description.vertexShader = "assets/shaders/fullscreen_triangle.vert.spv";
    description.fragmentShader = "assets/shaders/tone_map.frag.spv";
    description.resources.fragmentSamplers = 2;
    description.resources.fragmentStorageBuffers = 1;
    description.resources.fragmentUniforms = 1;
    description.colourFormat = format;
    return std::make_unique<VulkanPipeline>(device, layouts, description);
}

PipelineProgress VulkanRenderer::pipelineProgress() const {
    return device.getPipelineCompiler().progress();
}

void VulkanRenderer::finishPipelines() {
    device.getPipelineCompiler().waitAll();
}
