#include "render/vulkan/vulkan_renderer.h"
#include "core/blue_noise.h"
#include "render/gpu/brdf.h"
#include "render/gpu/gpu_depth_range.h"
#include "render/gpu/material_uniforms.h"
#include "render/vulkan/vulkan_renderer_parts.h"
#include "render/window_display.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace {
    VkSamplerCreateInfo samplerInfo(VkFilter filter, VkSamplerMipmapMode mipmaps, VkSamplerAddressMode address) {
        VkSamplerCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        info.magFilter = filter;
        info.minFilter = filter;
        info.mipmapMode = mipmaps;
        info.addressModeU = address;
        info.addressModeV = address;
        info.addressModeW = address;
        info.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        return info;
    }
}

/*
* The same filtering SDL_GPU's samplers had. Surfaces: blended between the four nearest texels and the two nearest mip
* levels (trilinear), repeating past 0..1, and sampled along the strip a grazing view covers (anisotropic, up to 16
* samples or the GPU's limit). Any number of levels may be read (SDL set each texture's own count; the GPU clamps to
* what an image has anyway). The shadow sampler compares instead of returning depth: with reversed-Z a point is lit
* when its depth is at least the stored one, and linear filtering blends the four nearest comparisons.
*/
void VulkanRenderer::createSamplers() {
    VkSamplerCreateInfo surface = samplerInfo(VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_LINEAR, VK_SAMPLER_ADDRESS_MODE_REPEAT);
    surface.anisotropyEnable = VK_TRUE;
    surface.maxAnisotropy = std::min(16.0f, device.getLimits().maxSamplerAnisotropy);
    surface.maxLod = VK_LOD_CLAMP_NONE;
    surfaceSampler = device.createSampler(surface);

    tableSampler = device.createSampler(samplerInfo(VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_LINEAR, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE));
    nearestSampler = device.createSampler(samplerInfo(VK_FILTER_NEAREST, VK_SAMPLER_MIPMAP_MODE_NEAREST, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE));
    linearSampler = device.createSampler(samplerInfo(VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_NEAREST, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE));

    VkSamplerCreateInfo pyramid = samplerInfo(VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_LINEAR, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
    pyramid.maxLod = VK_LOD_CLAMP_NONE;
    pyramidSampler = device.createSampler(pyramid);

    VkSamplerCreateInfo nearestLevels = samplerInfo(VK_FILTER_NEAREST, VK_SAMPLER_MIPMAP_MODE_NEAREST, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
    nearestLevels.maxLod = VK_LOD_CLAMP_NONE;
    nearestLevelsSampler = device.createSampler(nearestLevels);

    VkSamplerCreateInfo shadow = samplerInfo(VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_NEAREST, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
    shadow.compareEnable = VK_TRUE;
    shadow.compareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;
    shadowSampler = device.createSampler(shadow);

    shadowDepthSampler = device.createSampler(samplerInfo(VK_FILTER_NEAREST, VK_SAMPLER_MIPMAP_MODE_NEAREST, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE));
}

/*
* The atlas is drawn into as a depth target and read as a texture, and kept between frames. It starts cleared to the
* far depth ("nothing in the way") and readable, which is the state every frame leaves it in.
*/
void VulkanRenderer::createShadowAtlas(const ShadowAtlasSize& size) {
    ImageDescription description;
    description.format = depthFormat;
    description.width = size.width;
    description.height = size.height;
    description.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    description.aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    description.name = "Shadow atlas";
    shadowAtlas = VulkanImage{device, description};

    uploads.run([&](VkCommandBuffer commands) {
        shadowAtlas.transition(commands, ImageState::TransferDestination, ImageContents::Discard);

        const VkClearDepthStencilValue far{gpuFarDepth, 0};
        VkImageSubresourceRange range{};
        range.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        range.levelCount = 1;
        range.layerCount = 1;
        vkCmdClearDepthStencilImage(commands, shadowAtlas.get(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &far, 1, &range);

        shadowAtlas.transition(commands, ImageState::DepthFragmentRead);
    });
}

/*
* The atlas the shadow settings need (Ultra cascades grow it from 128 to 384 MB). When that changes, a new atlas replaces
* the old one once the GPU has finished with it, and the layout and the memory of what was drawn start again, so every
* shadow is redrawn on this frame.
*/
void VulkanRenderer::ensureShadowAtlas(const ShadowAtlasSize& size) {
    if (shadowLayout.size() == size) {
        return;
    }

    device.waitIdle();
    createShadowAtlas(size);
    shadowLayout = ShadowAtlasLayout{size};
    shadowMemory.forgetAll();
    // The still copies are kept by the old atlas's squares.
    stillShadows.clear();
}

/*
* The coloured shadow maps are drawn into as colour targets and read by fragment and compute shaders (the main pass,
* the fog's grid), and kept between frames like the atlas. They start cleared to no glass, a white tint and the far
* depth, and readable; every tile is redrawn, since the new maps hold none of the glass the cached tiles had.
*/
void VulkanRenderer::ensureGlassShadowMaps(const ShadowAtlasSize& atlas) {
    const ShadowAtlasSize size = glassShadowMapSize(atlas);

    if (glassMapSize == size) {
        return;
    }

    if (glassMapSize.width > 0) {
        device.waitIdle();
    }

    const auto makeMap = [&](VkFormat format, const char* name) {
        ImageDescription description;
        description.format = format;
        description.width = size.width;
        description.height = size.height;
        description.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        description.name = name;
        return VulkanImage{device, description};
    };

    glassShadowTint = makeMap(glassTintFormat, "Glass shadow tint");
    glassShadowDepth = makeMap(glassDepthFormat, "Glass shadow depth");

    uploads.run([&](VkCommandBuffer commands) {
        VkImageSubresourceRange range{};
        range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        range.levelCount = 1;
        range.layerCount = 1;

        const auto clear = [&](VulkanImage& image, const VkClearColorValue& value) {
            image.transition(commands, ImageState::TransferDestination, ImageContents::Discard);
            vkCmdClearColorImage(commands, image.get(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &range);
            image.transition(commands, ImageState::SurfaceRead);
        };

        clear(glassShadowTint, VkClearColorValue{{1.0f, 1.0f, 1.0f, 1.0f}});
        clear(glassShadowDepth, VkClearColorValue{{gpuFarDepth, 0.0f, 0.0f, 0.0f}});
    });

    glassMapSize = size;
    shadowMemory.forgetAll();
}

/*
* White stands in for a missing texture (it multiplies a colour or factor by 1). The specular albedo table of
* physically based shading is integrated on the CPU (render/gpu/brdf.h), two 16-bit channels per texel.
*/
void VulkanRenderer::createFixedTextures() {
    const std::array<std::uint8_t, 4> white{255, 255, 255, 255};
    whiteTexture = std::make_unique<VulkanTexture>(device, uploads, 1, 1, white, surfaceTexture(TextureEncoding::Srgb));
    bindlessTextures->write(whiteTextureSlot, whiteTexture->getView(), surfaceSampler.get());

    const BrdfTable table = buildBrdfTable(jobs);
    const std::vector<std::uint16_t> texels = brdfTableTexels(table);

    VulkanTextureDescription description;
    description.format = VK_FORMAT_R16G16_UNORM;
    description.bytesPerTexel = 2 * sizeof(std::uint16_t);
    description.surface = false;

    brdfTable = std::make_unique<VulkanTexture>(
        device, uploads, table.size, table.size,
        std::span<const std::uint8_t>{reinterpret_cast<const std::uint8_t*>(texels.data()), texels.size() * sizeof(std::uint16_t)},
        description);

    // In the light probes' irradiance format; the distance atlas's binding reads it too (a sampler does not care).
    const std::array<std::uint8_t, 8> black{};
    VulkanTextureDescription noProbes;
    noProbes.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    noProbes.bytesPerTexel = 8;
    noProbes.surface = false;
    noProbesTexture = std::make_unique<VulkanTexture>(device, uploads, 1, 1, black, noProbes);

    // Ambient occlusion's noise: three blue noise tiles (core/blue_noise.h) as one texture's channels, exact floats.
    const int noiseSize = AO_BLUE_NOISE_SIZE;
    const std::array<std::vector<float>, 3> channels{makeBlueNoise(noiseSize, 1u), makeBlueNoise(noiseSize, 2u), makeBlueNoise(noiseSize, 3u)};
    std::vector<float> noiseTexels(static_cast<std::size_t>(noiseSize * noiseSize * 4), 0.0f);

    for (std::size_t texel = 0; texel < channels[0].size(); ++texel) {
        for (std::size_t channel = 0; channel < channels.size(); ++channel) {
            noiseTexels[texel * 4 + channel] = channels[channel][texel];
        }
    }

    VulkanTextureDescription noise;
    noise.format = VK_FORMAT_R32G32B32A32_SFLOAT;
    noise.bytesPerTexel = 4 * sizeof(float);
    noise.surface = false;
    blueNoiseTexture = std::make_unique<VulkanTexture>(
        device, uploads, noiseSize, noiseSize,
        std::span<const std::uint8_t>{reinterpret_cast<const std::uint8_t*>(noiseTexels.data()), noiseTexels.size() * sizeof(float)}, noise);
    noProbeStates = VulkanBuffer{device.getAllocator(), sizeof(GpuProbeState), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, BufferMemory::Gpu};
    noProbeCascades = VulkanBuffer{device.getAllocator(), sizeof(GpuProbeCascade), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, BufferMemory::Gpu};
    noTerrainHeights = VulkanBuffer{device.getAllocator(), sizeof(GpuTerrainHeightsHeader), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, BufferMemory::Gpu};
    noHangingVertices = VulkanBuffer{device.getAllocator(), sizeof(std::array<std::uint32_t, 3>), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, BufferMemory::Gpu};
    noThinningCards = VulkanBuffer{device.getAllocator(), sizeof(GpuThinningRecord), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, BufferMemory::Gpu};
    noPlacedRecords = VulkanBuffer{device.getAllocator(), sizeof(GpuInstance), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, BufferMemory::Gpu};
}

/*
* The scene image and its depth follow the render size (the frame's size times the render scale while temporal
* anti-aliasing upscales), and so do the clusters' light lists; the history follows the frame's. The GPU may still read
* the old ones, so it is waited for before they go (only on a resize, a new render scale, or around a golden capture).
*/
void VulkanRenderer::ensureFrameTextures(std::uint32_t width, std::uint32_t height, const RenderSettings& settings) {
    validateUpscaling(settings.upscaling);
    const float scale = appliedRenderScale(settings.upscaling);
    const bool dlssUpscales = activeUpscaler(settings.upscaling, upscalerSupport()) == Upscaler::Dlss;
    const RenderSize scene = dlssUpscales ? dlss->renderSize(width, height, scale) : renderSize(width, height, scale);

    if (depth && frameWidth == width && frameHeight == height && sceneSize == scene) {
        return;
    }

    ImageDescription depthDescription;
    depthDescription.format = depthFormat;
    depthDescription.width = scene.width;
    depthDescription.height = scene.height;
    depthDescription.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT; // sampled: measured for the cascades
    depthDescription.aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    depthDescription.name = "Scene depth";
    VulkanImage depthReplacement{device, depthDescription};

    ImageDescription solidDescription;
    solidDescription.format = solidMaskFormat;
    solidDescription.width = scene.width;
    solidDescription.height = scene.height;
    solidDescription.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    solidDescription.name = "Solid mask";
    VulkanImage solidReplacement{device, solidDescription};

    ImageDescription sceneDescription;
    sceneDescription.format = sceneColourFormat;
    sceneDescription.width = scene.width;
    sceneDescription.height = scene.height;
    // Transfer source: a capture without temporal anti-aliasing copies it out.
    // Storage: screen-space reflections change it in place.
    sceneDescription.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                             VK_IMAGE_USAGE_STORAGE_BIT;
    sceneDescription.name = "Scene colour";
    VulkanImage sceneReplacement{device, sceneDescription};

    VulkanBuffer masksReplacement{device.getAllocator(), clusterMaskBytes(static_cast<int>(scene.width), static_cast<int>(scene.height)),
                                  VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, BufferMemory::Gpu};

    device.waitIdle();
    depth = std::move(depthReplacement);
    solidMask = std::move(solidReplacement);
    sceneColour = std::move(sceneReplacement);
    clusterMasks = std::move(masksReplacement);
    taa->ensureSize(width, height, scene);
    reactiveMask->ensureSize(scene);
    opaquePicture->ensureSize(scene);
    fsr->ensureSize(width, height);
    dlss->ensureSize(width, height);
    reflections->ensureSize(scene);
    meshClusterCulling->ensureSize(scene);

    if (mirroredLights && mirroredLights->hasImages()) {
        mirroredLights->ensureSize(scene);
    }

    if (ambientOcclusion->hasImages()) {
        ambientOcclusion->ensureSize(scene, ambientOcclusion->isHalfResolution());
    }

    if (contactShadows->hasImages()) {
        contactShadows->ensureSize(scene);
    }

    fsrHistory = false;
    dlssHistory = false;
    previousPictureUsable = false;
    frameWidth = width;
    frameHeight = height;
    sceneSize = scene;
}

/*
* Windows reports HDR per monitor, and it changes while the game runs, so it is read every frame (a cheap property
* lookup). Whether the swapchain can be scRGB is asked of the driver only when HDR comes on.
*/
void VulkanRenderer::updateDisplayOutput(const DisplaySettings& settings) {
    DisplayCapabilities capabilities = readWindowDisplay(window);

    if (capabilities.hdrEnabled == displayCapabilities.hdrEnabled) {
        capabilities.hdrSwapchainSupported = displayCapabilities.hdrSwapchainSupported;
    }
    else if (capabilities.hdrEnabled) {
        capabilities.hdrSwapchainSupported = swapchain.supportsHdr();
    }

    displayCapabilities = capabilities;
    displayOutput = chooseDisplayOutput(settings, displayCapabilities);
}
