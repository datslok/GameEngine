#include "render/vulkan/vulkan_renderer.h"
#include "core/profiler.h"
#include "render/gpu/material_uniforms.h"
#include "render/vulkan/vulkan_check.h"
#include "render/vulkan/vulkan_renderer_parts.h"

#include "imgui/imgui_impl_vulkan.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

VulkanRenderer::VulkanRenderer(SDL_Window* window, JobSystem& jobs, bool validation, std::uint32_t requestedFramesInFlight):
    window(window),
    jobs(jobs),
    device(window, validation, streamline.getExtensions()),
    layouts(device.getDevice()),
    uploads(device),
    swapchain(device, window),
    framesInFlight(validFramesInFlight(requestedFramesInFlight))
{
    creationClock.lap("streamline, device and swapchain", profilerSeconds());
    checkFormats();
    createFrames();
    createSamplers();
    createSceneLayout();
    creationClock.lap("frames and layouts", profilerSeconds());

    // Before the main pass's pipelines, which draw into its surfaces.
    reflections = std::make_unique<VulkanReflections>(device, nearestSampler.get(), linearSampler.get(), pyramidSampler.get(), nearestLevelsSampler.get(),
                                                      framesInFlight);
    reflectionProbe = std::make_unique<VulkanReflectionProbe>(device, nearestSampler.get(), pyramidSampler.get());
    creationClock.lap("reflections", profilerSeconds());
    createPipelines();
    creationClock.lap("pipelines asked for", profilerSeconds());
    createShadowAtlas(shadowLayout.size());
    createFixedTextures();
    creationClock.lap("shadow atlas and textures", profilerSeconds());

    bloom = std::make_unique<VulkanBloom>(device, layouts, linearSampler.get());
    atmosphere = std::make_unique<VulkanAtmosphere>(device, layouts, linearSampler.get(), sceneColourFormat, depthFormat);
    starPass = std::make_unique<VulkanStars>(device, layouts, sceneColourFormat, depthFormat);
    beaconPass = std::make_unique<VulkanBeacons>(device, layouts, bindlessTextures->getLayout(), sceneLayout->getFrameLayout(), sceneColourFormat, depthFormat);
    debugLines = std::make_unique<VulkanDebugLines>(device, layouts, framesInFlight);
    overlay = std::make_unique<VulkanOverlay>(device, layouts, nearestSampler.get());
    depthRange = std::make_unique<VulkanDepthRange>(device, nearestSampler.get(), framesInFlight);
    mirrorDepthRange = std::make_unique<VulkanDepthRange>(device, nearestSampler.get(), framesInFlight);
    ambientOcclusion = std::make_unique<VulkanAmbientOcclusion>(device, nearestSampler.get(), framesInFlight, bindlessTextures->getLayout(),
                                                                sceneLayout->getFrameLayout());
    contactShadows = std::make_unique<VulkanContactShadows>(device, nearestSampler.get(), framesInFlight);
    virtualShadows = std::make_unique<VulkanVirtualShadows>(device, nearestSampler.get(), framesInFlight);
    motionBlur = std::make_unique<VulkanMotionBlur>(device, nearestSampler.get(), framesInFlight);
    depthOfField = std::make_unique<VulkanDepthOfField>(device, nearestSampler.get(), linearSampler.get(), framesInFlight);
    planarReflection = std::make_unique<VulkanPlanarReflection>(device, linearSampler.get(), sceneColourFormat, depthFormat);
    fog = std::make_unique<VulkanFog>(device, uploads, linearSampler.get(), nearestSampler.get(), bindlessTextures->getLayout(), sceneLayout->getFrameLayout());
    cameraCulling = std::make_unique<VulkanCameraCulling>(device, framesInFlight);
    lastingInstances = std::make_unique<VulkanLastingBuffer>(device, sizeof(GpuInstance));
    lastingMaterials = std::make_unique<VulkanLastingBuffer>(device, sizeof(GpuMaterial));
    lastingPreviousModels = std::make_unique<VulkanLastingBuffer>(device, sizeof(std::array<float, 16>));
    lianaShapeRecords = std::make_unique<VulkanLastingBuffer>(device, sizeof(LianaShape));
    meshPool = std::make_unique<VulkanMeshPool>(device, uploads);
    cullFrameStyles.resize(framesInFlight);
    cullFrameViews.resize(framesInFlight);
    cullFrameDraws.resize(framesInFlight);
    cullCompares.resize(framesInFlight);
    meshClusterCulling = std::make_unique<VulkanMeshClusterCulling>(device, nearestLevelsSampler.get(), framesInFlight);
    meshClusterCompares.resize(framesInFlight);

    // The sun's casters' passes test no occlusion, so their pyramids (bound, never read) are one texel.
    virtualShadowClusters = std::make_unique<VulkanMeshClusterCulling>(device, nearestLevelsSampler.get(), framesInFlight);
    virtualShadowClusters->ensureSize(RenderSize{1, 1});
    wind = std::make_unique<VulkanWind>(device, uploads, surfaceSampler.get());
    planting = std::make_unique<VulkanPlanting>(device, uploads, framesInFlight);
    placedDrawing = std::make_unique<VulkanPlacedDrawing>(device, framesInFlight);
    twigDrawing = std::make_unique<VulkanTwigDrawing>(device, framesInFlight);
    bonePosing = std::make_unique<VulkanBonePosing>(device, bindlessTextures->getLayout(), sceneLayout->getFrameLayout(), framesInFlight);
    lianaTrees = std::make_unique<VulkanLianaTrees>(device, bindlessTextures->getLayout(), sceneLayout->getFrameLayout(), framesInFlight);
    skyVisibility = std::make_unique<VulkanSkyVisibility>(device, uploads, nearestSampler.get());
    eyeAdaptation = std::make_unique<VulkanEyeAdaptation>(device, nearestSampler.get(), framesInFlight);
    taa = std::make_unique<VulkanTaa>(device, nearestSampler.get(), linearSampler.get());
    reactiveMask = std::make_unique<VulkanReactiveMask>(device, nearestSampler.get());
    opaquePicture = std::make_unique<VulkanOpaquePicture>(device, nearestSampler.get(), linearSampler.get(), pyramidSampler.get());
    creationClock.lap("passes", profilerSeconds());
    fsr = std::make_unique<VulkanFsr>(device);
    creationClock.lap("FSR", profilerSeconds());
    dlss = std::make_unique<VulkanDlss>(device, streamline);

    if (dlss->isAvailable()) {
        swapchain.setPresentFunction(streamline.presentFunction(device.getDevice()));
    }
    creationClock.lap("DLSS", profilerSeconds());
    createRayTracing();
    creationClock.lap("ray tracing", profilerSeconds());

    if (swapchain.rebuild(false, presentMode, framesInFlight)) {
        swapchainFramesInFlight = framesInFlight;
        createScreenPipelines(swapchain.getFormat());
    }

    creationClock.lap("swapchain rebuilt", profilerSeconds());
    SDL_Log("%s", creationClock.describe("Renderer start").c_str());
}

// Nothing may be destroyed while the GPU might still use it, so the destructor waits; the members then go in reverse order.
VulkanRenderer::~VulkanRenderer() {
    device.waitIdle();

    if (debugUiStarted) {
        ImGui_ImplVulkan_Shutdown();
        debugUiStarted = false;
    }

    // Streamline frees DLSS's images and lets go of the device while the device is still there; nothing presents after.
    swapchain.setPresentFunction(nullptr);
    dlss.reset();
    streamline.shutdown();
}

UpscalerSupport VulkanRenderer::upscalerSupport() const {
    return UpscalerSupport{.fsr = fsr->isAvailable(), .dlss = dlss->isAvailable()};
}

// The formats every GPU worth supporting has, checked once so a missing one fails clearly at start-up.
void VulkanRenderer::checkFormats() const {
    if (!device.supportsFormat(depthFormat, VK_FORMAT_FEATURE_2_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT |
                                            VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) {
        throw std::runtime_error("This GPU cannot sample a 32-bit depth image with filtering, which shadows need");
    }

    if (!device.supportsFormat(sceneColourFormat, VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT)) {
        throw std::runtime_error("This GPU cannot draw into a 16-bit float image, which HDR rendering needs");
    }

    if (!device.supportsFormat(VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT) ||
        !device.supportsFormat(sceneColourFormat, VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) {
        throw std::runtime_error("This GPU cannot keep the motion and history images temporal anti-aliasing needs");
    }

    if (!device.supportsFormat(VK_FORMAT_R16G16_UNORM, VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) {
        throw std::runtime_error("This GPU cannot sample a 16-bit two-channel image, which physically based shading needs");
    }

    // Clustered shading's pixels share their light lists across the wave (subgroupOr in triangle.frag), and the depth
    // measurement combines its invocations' depths the same way (depth_range.comp). Every desktop GPU with Vulkan 1.3
    // has it, but it is not required by the standard for fragment shaders, so ask.
    const VkPhysicalDeviceSubgroupProperties subgroups = device.getSubgroupProperties();
    if ((subgroups.supportedStages & VK_SHADER_STAGE_FRAGMENT_BIT) == 0 || (subgroups.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT) == 0 ||
        (subgroups.supportedOperations & VK_SUBGROUP_FEATURE_ARITHMETIC_BIT) == 0) {
        throw std::runtime_error("This GPU cannot combine values across a group of pixels (subgroup arithmetic), which clustered shading and the cascades' fit need");
    }
}

/*
* Each frame in flight gets its own command buffer, fence, acquire semaphore, descriptor sets, uniform buffer, scene
* buffers and timestamp pool, so the CPU can fill one while the GPU still reads another. The fence starts signalled: no frame is
* pending yet. The scene buffers grow to fit the busiest frame they have held. Images only the GPU writes (the
* scene, depth, bloom, the shadow atlas, the overlay) are shared: the GPU runs submissions in order, and each pass's
* barriers also wait for the previous frame's use of them.
*/
void VulkanRenderer::createFrames() {
    frames.clear();
    frameIndex = 0;

    for (std::uint32_t index = 0; index < framesInFlight; ++index) {
        Frame frame;
        frame.commandPool = device.createCommandPool();
        frame.finished = device.createFence(true);
        frame.imageAcquired = device.createSemaphore();
        frame.descriptors = std::make_unique<FrameDescriptors>(device.getDevice());
        frame.uniforms = std::make_unique<FrameUniforms>(device, layouts);
        frame.indirect = std::make_unique<VulkanIndirectCommands>(device);
        frame.scene = std::make_unique<SceneBuffers>(device.getAllocator());

        VkCommandBufferAllocateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        info.commandPool = frame.commandPool.get();
        info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        info.commandBufferCount = 1;
        vulkanCheck(vkAllocateCommandBuffers(device.getDevice(), &info, &frame.commands), "Frame command buffer allocation failed");
        device.nameObject(VK_OBJECT_TYPE_COMMAND_BUFFER, reinterpret_cast<std::uint64_t>(frame.commands), "Frame commands");

        if (device.getTimestampValidBits() > 0) {
            frame.timestamps = device.createTimestampPool(gpuTimestampCount);
        }

        frames.push_back(std::move(frame));
    }
}

std::string VulkanRenderer::describeSkyPoints(const Vec3& place) const {
    return skyVisibility->describePoints(place);
}

bool VulkanRenderer::tracesProbes(const FrameDescription& description, const RenderSettings& settings) const {
    return ddgi && settings.rayTracing && settings.globalIllumination.enabled && description.lighting.probeCascades.has_value();
}

std::string VulkanRenderer::getDeviceName() const {
    return device.getName();
}

bool VulkanRenderer::supportsRayQueries() const {
    return device.supportsRayQueries();
}

bool VulkanRenderer::supportsBlockCompression() const {
    return device.supportsBlockCompression();
}

/*
* ImGui's Vulkan backend draws into the overlay image, whose format never changes, with dynamic rendering. It makes its
* own descriptor pool for its font atlas, and keeps one set of vertex buffers per frame it may have in flight (at least two).
*/
void VulkanRenderer::startDebugUi() {
    if (debugUiStarted) {
        return;
    }

    static constexpr VkFormat overlayFormat = vulkanOverlayFormat;

    ImGui_ImplVulkan_InitInfo info{};
    info.ApiVersion = VK_API_VERSION_1_3;
    info.Instance = device.getInstance();
    info.PhysicalDevice = device.getPhysicalDevice();
    info.Device = device.getDevice();
    info.QueueFamily = device.getQueueFamily();
    info.Queue = device.getQueue();
    info.DescriptorPoolSize = IMGUI_IMPL_VULKAN_MINIMUM_SAMPLED_IMAGE_POOL_SIZE;
    info.MinImageCount = 2;
    info.ImageCount = std::max<std::uint32_t>(2, maxFramesInFlight);
    info.UseDynamicRendering = true;
    info.PipelineInfoMain.PipelineRenderingCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    info.PipelineInfoMain.PipelineRenderingCreateInfo.colorAttachmentCount = 1;
    info.PipelineInfoMain.PipelineRenderingCreateInfo.pColorAttachmentFormats = &overlayFormat;

    if (!ImGui_ImplVulkan_Init(&info)) {
        throw std::runtime_error("Debug UI renderer start-up failed");
    }

    debugUiStarted = true;
}

void VulkanRenderer::beginDebugUiFrame() {
    ImGui_ImplVulkan_NewFrame();
}

void VulkanRenderer::stopDebugUi() {
    if (!debugUiStarted) {
        return;
    }

    device.waitIdle();
    ImGui_ImplVulkan_Shutdown();
    debugUiStarted = false;
}

/*
* Not every GPU and driver supports every mode, so check first and fall back to Vsync, which Vulkan guarantees. The
* swapchain is rebuilt with the new mode before the next frame.
*/
PresentMode VulkanRenderer::setPresentMode(PresentMode requested) {
    if (recording) {
        throw std::logic_error("Change the present mode between frames");
    }

    presentMode = swapchain.supportsPresentMode(requested) ? requested : PresentMode::Vsync;
    return presentMode;
}

PresentMode VulkanRenderer::getPresentMode() const {
    return presentMode;
}

/*
* The GPU may still be reading the frames' own buffers, so it is waited for before they go. Timings already read stay
* to be reported; those of frames not read yet are dropped with their pools. The swapchain is rebuilt before the next
* frame, since its image count depends on the number of frames in flight.
*/
std::uint32_t VulkanRenderer::setFramesInFlight(std::uint32_t requested) {
    if (recording) {
        throw std::logic_error("Change the frames in flight between frames");
    }

    const std::uint32_t count = validFramesInFlight(requested);

    if (count == framesInFlight) {
        return framesInFlight;
    }

    device.waitIdle();
    framesInFlight = count;
    createFrames();

    // A frame in flight that is no more would never come round to read its cloths' points.
    for (auto& [key, entry] : gpuCloths) {
        entry.readbackPending.fill(false);
    }
    debugLines->setFramesInFlight(count);
    depthRange->setFramesInFlight(count);
    mirrorDepthRange->setFramesInFlight(count);
    reflections->setFramesInFlight(count);
    eyeAdaptation->setFramesInFlight(count);
    cameraCulling->setFramesInFlight(count);
    planting->setFramesInFlight(count);
    placedDrawing->setFramesInFlight(count);
    twigDrawing->setFramesInFlight(count);
    bonePosing->setFramesInFlight(count);
    lianaTrees->setFramesInFlight(count);
    cullFrameStyles.assign(count, {});
    cullFrameViews.assign(count, {});
    cullFrameDraws.assign(count, 0);
    cullCompares.assign(count, std::nullopt);
    meshClusterCulling->setFramesInFlight(count);
    meshClusterCompares.assign(count, std::nullopt);

    if (rayTracing) {
        rayTracing->setFramesInFlight(count);
    }

    if (mirroredLights) {
        mirroredLights->setFramesInFlight(count);
    }

    ambientOcclusion->setFramesInFlight(count);
    contactShadows->setFramesInFlight(count);
    virtualShadows->setFramesInFlight(count);
    lastVirtualShadowCounts.reset();
    virtualShadowClusters->setFramesInFlight(count);
    lastVirtualShadowCasters.reset();
    lastVirtualShadowDrawn.reset();
    motionBlur->setFramesInFlight(count);
    depthOfField->setFramesInFlight(count);

    // A frame in flight that is no more would never come round to read the probes' relocation it asked for.
    if (ddgi) {
        ddgi->collectAllRelocations();
    }

    return framesInFlight;
}

std::uint32_t VulkanRenderer::getFramesInFlight() const {
    return framesInFlight;
}

const RenderStats& VulkanRenderer::getLastFrameStats() const {
    return stats;
}

const DisplayOutput& VulkanRenderer::getDisplayOutput() const {
    return displayOutput;
}

float VulkanRenderer::getFrameAspectRatio() const {
    if (frameWidth == 0 || frameHeight == 0) {
        throw std::logic_error("No frame dimensions are available");
    }

    return static_cast<float>(frameWidth) / static_cast<float>(frameHeight);
}
