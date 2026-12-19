#pragma once

#include "render/vulkan/vulkan_device.h"

#include <cstddef>
#include <cstdint>

/*
* What more than one of VulkanRenderer's files uses, for them alone. The class is declared in vulkan_renderer.h and defined
* in vulkan_renderer.cpp and vulkan_renderer_*.cpp, a file a job, so a change compiles that job's code and not all of it
* (listed in CLAUDE.md beside this file).
*/

// The lit scene: 16-bit floats keep about three significant digits from a millionth up to 65504, plenty for light
// far brighter than white, at half the memory of 32-bit floats. Alpha is unused, but there is no 3-channel format.
inline constexpr VkFormat sceneColourFormat = VK_FORMAT_R16G16B16A16_SFLOAT;

// The depth prepass's solid mask: one byte a pixel, 1 solid, 0 a cut-out.
inline constexpr VkFormat solidMaskFormat = VK_FORMAT_R8_UNORM;
inline constexpr VkFormat depthFormat = VK_FORMAT_D32_SFLOAT;

// The coloured shadow maps: the tint in packed floats (4 bytes; a light's share 0..1, fine in the dark too), the
// nearest glass depth in a 16-bit float (reversed-Z keeps a float's relative precision in distance: about 1/2000
// of the way to the light). 6 bytes a texel at a quarter of the atlas's texels.
inline constexpr VkFormat glassTintFormat = VK_FORMAT_B10G11R11_UFLOAT_PACK32;
inline constexpr VkFormat glassDepthFormat = VK_FORMAT_R16_SFLOAT;

// Noise turned each frame (rough mirrors' footprints, ambient occlusion's slices) repeats after this many frames: far
// longer than temporal anti-aliasing remembers.
inline constexpr std::uint64_t noiseCycleFrames = 1024;

// Where each main pass pipeline is in mainPipelines: one bit per choice. A cut-out pipeline is only made, and only
// needed, without the prepass.
inline std::size_t mainPipelineIndex(bool afterPrepass, bool probes, bool reflectionSurfaces, bool cutOut, bool glassRays) {
    return (afterPrepass ? 1u : 0u) | (probes ? 2u : 0u) | (reflectionSurfaces ? 4u : 0u) | (cutOut && !afterPrepass ? 8u : 0u) |
           (glassRays ? 16u : 0u);
}

inline std::size_t capturePipelineIndex(bool probes, bool cutOut, bool rays) {
    return (probes ? 1u : 0u) | (cutOut ? 2u : 0u) | (rays ? 4u : 0u);
}
