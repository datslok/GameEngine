#include "render/vulkan/vulkan_renderer.h"
#include "render/gpu/bone_records.h"
#include "render/gpu/material_uniforms.h"
#include "render/vulkan/render_pass.h"
#include "scene/mesh_clusters.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <span>
#include <stdexcept>
#include <vector>

/*
* A frame has few deforming meshes, so each looks through the frame's list. Every deforming mesh shows or holds once
* per frame, which keeps its ring of slots safe from the frames still in flight.
*/
void VulkanRenderer::showShapes(const FrameDescription& description) {
    for (const DeformedMesh& deformed : description.deformedMeshes) {
        if (!deformed.mesh.isValid() || deformed.mesh.index >= meshes.size() || !meshes[deformed.mesh.index]->isDeforming()) {
            throw std::invalid_argument("A deformed mesh was not uploaded as a deforming mesh");
        }
    }

    // A mesh a GPU cloth shapes takes the next slot for its shape pass, if that cloth is in this frame's work.
    gpuShapeSlots.clear();
    const auto shapedByCloth = [&](std::size_t index) {
        return std::any_of(clothWork.begin(), clothWork.end(), [index](const ClothWork& work) { return work.mesh.isValid() && work.mesh.index == index; });
    };

    for (std::size_t index = 0; index < meshes.size(); ++index) {
        VulkanMesh& mesh = *meshes[index];
        if (!mesh.isDeforming()) {
            continue;
        }

        const auto shown = std::find_if(description.deformedMeshes.begin(), description.deformedMeshes.end(),
                                        [index](const DeformedMesh& deformed) { return deformed.mesh.index == index; });
        if (shown == description.deformedMeshes.end()) {
            mesh.holdShape();
        } else if (shown->shapedOnGpu) {
            if (shapedByCloth(index)) {
                gpuShapeSlots[static_cast<std::uint32_t>(index)] = mesh.advanceGpuShape(shown->shape);
            } else {
                mesh.holdShape();
            }
        } else {
            mesh.showShape(shown->vertices, shown->shape);
        }
    }
}

// The shader would read an empty slot of the texture array for a texture that was never uploaded; better to stop here.
void VulkanRenderer::checkTexturesUploaded(const Material& material) const {
    for (TextureHandle handle : {material.texture, material.metallicRoughnessTexture, material.normalTexture, material.occlusionTexture,
                                 material.emissiveTexture, material.transmissionTexture, material.thicknessTexture}) {
        if (handle.isValid() && handle.index >= textures.size()) {
            throw std::out_of_range("Material texture handle has not been uploaded");
        }
    }
}

SampledImage VulkanRenderer::sampled(const VulkanTexture& texture) const {
    return SampledImage{texture.getView(), texture.isSurface() ? surfaceSampler.get() : tableSampler.get(),
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
}

VertexEntries VulkanRenderer::uploadMesh(const IndexedMesh& mesh, bool deforming, ClusterLevels levels) {
    return uploadMeshes({MeshUpload{&mesh, deforming, levels}}).front();
}

/*
* The meshes going into the pools have their clusters built first, all at once on every thread (the build is the
* uploads' largest cost, five times one level's with every level: docs/research/VIRTUALGEOMETRY.md), then every mesh
* goes up in order on this thread, which owns the upload queue.
*/
std::vector<VertexEntries> VulkanRenderer::uploadMeshes(const std::vector<MeshUpload>& batch) {
    if (recording) {
        throw std::logic_error("Upload meshes before beginning a frame");
    }

    std::vector<MeshClusterBuild> pooled;

    for (const MeshUpload& upload : batch) {
        if (meshPool && !upload.deforming) {
            pooled.push_back({upload.mesh, upload.levels, upload.given});
        }
    }

    const auto started = std::chrono::steady_clock::now();
    const std::vector<MeshClusters> clusters = buildMeshClusters(pooled, jobs);
    meshClusterBuildSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();

    std::vector<VertexEntries> entries;
    entries.reserve(batch.size());
    std::size_t nextClusters = 0;

    for (const MeshUpload& upload : batch) {
        const bool isPooled = meshPool && !upload.deforming;
        entries.push_back(uploadOneMesh(*upload.mesh, upload.deforming, isPooled ? &clusters[nextClusters++] : nullptr));
    }

    return entries;
}

// Uploads wait for the GPU with their own command buffer, so they must happen between frames. A texture takes its slot
// in the bindless array at once (slots in-flight frames do not read may change while they run).
// With ray tracing, each mesh also gets its acceleration structure, numbered like the mesh.
VertexEntries VulkanRenderer::uploadOneMesh(const IndexedMesh& mesh, bool deforming, const MeshClusters* clusters) {
    if (!mesh.hanging.empty() && mesh.hanging.size() != mesh.vertices.size()) {
        throw std::invalid_argument("A hanging mesh needs one hanging entry a vertex");
    }

    meshes.push_back(std::make_unique<VulkanMesh>(device, uploads, mesh, deforming, meshPool.get(), clusters));

    if (rayTracing) {
        rayTracing->addMesh(uploads, *meshes.back());
    }

    VertexEntries entries;

    // Its entries follow every earlier hanging mesh's; copied to the GPU once before the next frame.
    if (!mesh.hanging.empty()) {
        entries.hanging = static_cast<std::uint32_t>(hangingRecords.size()) + 1;
        std::transform(mesh.hanging.begin(), mesh.hanging.end(), std::back_inserter(hangingRecords), packHangingVertex);
        hangingChanged = true;
    }

    // Its bones' bindings at its place in the pool (render/gpu/bone_records.h), the list grown to it.
    if (!mesh.swayBindings.empty()) {
        placeSwayBindings(swayBindingRecords, mesh, meshes.back()->getPlacement());
        swayBindingsChanged = true;
    }

    // Its header and a record a vertex likewise (packCardThinning).
    const std::vector<GpuThinningRecord> thinning = packCardThinning(mesh);

    if (!thinning.empty()) {
        entries.thinning = static_cast<std::uint32_t>(thinningRecords.size()) + 1;
        thinningRecords.insert(thinningRecords.end(), thinning.begin(), thinning.end());
        thinningChanged = true;
    }

    return entries;
}

/*
* The per-vertex records (the hanging vertices, the thinned cards) change only as meshes arrive (at start-up), so they
* live in GPU memory, copied there whole through a staging buffer when new ones came; the frames in flight may still
* read the old buffer, so the GPU is waited for first.
*/
void VulkanRenderer::updateVertexRecords(const void* records, VkDeviceSize bytes, bool& changed, VulkanBuffer& buffer) {
    if (!changed) {
        return;
    }

    device.waitIdle();
    buffer = gpuBufferHolding(device, uploads, records, bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    changed = false;
}

void VulkanRenderer::uploadTexture(Uint32 width, Uint32 height, std::span<const Uint8> pixels, TextureEncoding encoding, std::span<const ImageLevel> mips) {
    if (recording) {
        throw std::logic_error("Upload textures before beginning a frame");
    }

    textures.push_back(std::make_unique<VulkanTexture>(device, uploads, width, height, pixels, surfaceTexture(encoding), mips));
    const TextureHandle handle{static_cast<std::uint32_t>(textures.size() - 1)};
    bindlessTextures->write(bindlessTextureSlot(handle), textures.back()->getView(), surfaceSampler.get());
}

void VulkanRenderer::uploadCompressedTexture(const CompressedTexture& texture) {
    if (recording) {
        throw std::logic_error("Upload textures before beginning a frame");
    }

    textures.push_back(std::make_unique<VulkanTexture>(device, uploads, texture));
    const TextureHandle handle{static_cast<std::uint32_t>(textures.size() - 1)};
    bindlessTextures->write(bindlessTextureSlot(handle), textures.back()->getView(), surfaceSampler.get());
}

std::size_t VulkanRenderer::getMeshCount() const {
    return meshes.size();
}

std::size_t VulkanRenderer::getTextureCount() const {
    return textures.size();
}
