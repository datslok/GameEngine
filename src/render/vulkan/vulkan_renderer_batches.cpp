#include "render/vulkan/vulkan_renderer.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
    // The pass's pipeline and cull mode for a batch drawn one way, set only when they change from the last batch's.
    class BatchState {
    public:
        explicit BatchState(const BatchPipelines& pipelines):
            pipelines(pipelines)
        {
        }

        void use(VkCommandBuffer commands, bool cutOut, bool doubleSided) {
            const VkPipeline wanted = cutOut ? pipelines.cutOut : pipelines.plain;

            if (wanted != bound) {
                vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, wanted);
                bound = wanted;
            }

            const VkCullModeFlags wantedCull = doubleSided ? static_cast<VkCullModeFlags>(VK_CULL_MODE_NONE) : pipelines.cull;

            if (wantedCull != cull) {
                vkCmdSetCullMode(commands, wantedCull);
                cull = wantedCull;
            }
        }

    private:
        const BatchPipelines& pipelines;
        VkPipeline bound = VK_NULL_HANDLE;
        VkCullModeFlags cull = VK_CULL_MODE_FLAG_BITS_MAX_ENUM;
    };
}

/*
* One instanced draw per batch: the mesh's buffers bound, and every instance of it drawn at once (gl_InstanceIndex counts
* from firstInstance, the batch's first entry in the draw list, which names each instance). The draw is indirect: its command
* (packDrawCommand) written into the frame's VulkanIndirectCommands, the first step of GPU-driven drawing. Each batch is drawn by the
* pass's pipeline for how it is drawn, bound when it changes (cut-outs come last, so at most once), and the cull mode set
* when it changes: none for double-sided batches. The scene's sets and push constants stay bound across the pipelines,
* which share their layout. Returns how many draw calls that took.
*/
std::pair<std::size_t, std::size_t> VulkanRenderer::batchTriangles(const std::vector<DrawBatch>& batches) const {
    std::pair<std::size_t, std::size_t> triangles{0, 0};

    for (const DrawBatch& batch : batches) {
        const std::size_t drawn = static_cast<std::size_t>(meshes.at(batch.mesh.index)->getIndexCount() / 3) * batch.instanceCount;
        triangles.first += drawn;
        triangles.second += batch.cutOut ? drawn : 0;
    }

    return triangles;
}

/*
* Consecutive pooled batches drawn the same way go in one multi-draw (drawRuns): their commands written side by side
* (writeRun keeps a run in one chunk, so a run longer than a chunk takes a call a chunk), the pools bound once. A mesh
* with its own buffers is bound and drawn alone. Returns the draw calls.
*/
std::size_t VulkanRenderer::drawBatches(VkCommandBuffer commands, const std::vector<DrawBatch>& batches, const BatchPipelines& pipelines) const {
    BatchState state{pipelines};
    bool poolsBound = false;
    std::size_t calls = 0;
    std::vector<GpuDrawCommand> run;

    for (const DrawRun& drawRun : drawRuns(batches, [this](MeshHandle mesh) { return pooledMesh(mesh); })) {
        const DrawBatch& first = batches[drawRun.first];
        state.use(commands, first.cutOut, first.doubleSided);

        if (!drawRun.pooled) {
            const MeshPlacement& placed = bindMesh(commands, first.mesh, pipelines.previousShapes);
            poolsBound = false;
            const VulkanIndirectCommands::Slot slot = frames[frameIndex].indirect->write(packDrawCommand(first, placed));
            vkCmdDrawIndexedIndirect(commands, slot.buffer, slot.offset, 1, sizeof(GpuDrawCommand));
            ++calls;
            continue;
        }

        if (!poolsBound) {
            bindPools(commands, pipelines.previousShapes);
            poolsBound = true;
        }

        for (std::size_t start = 0; start < drawRun.count; start += indirectChunkCommands) {
            const std::size_t count = std::min<std::size_t>(indirectChunkCommands, drawRun.count - start);
            run.clear();

            for (std::size_t batch = drawRun.first + start; batch < drawRun.first + start + count; ++batch) {
                run.push_back(packDrawCommand(batches[batch], meshes.at(batches[batch].mesh.index)->getPlacement()));
            }

            const VulkanIndirectCommands::Slot slot = frames[frameIndex].indirect->writeRun(run);
            vkCmdDrawIndexedIndirect(commands, slot.buffer, slot.offset, static_cast<std::uint32_t>(count), sizeof(GpuDrawCommand));
            ++calls;
        }
    }

    return calls;
}

/*
* GPU-culled groups: each style's pooled run drawn by one vkCmdDrawIndexedIndirectCount over its packed commands, the
* GPU's count telling how many draw something (the CPU never learns it in time); then the groups with buffers of their
* own (deforming meshes), each by its own command, empty or not. Returns the draw calls.
*/
std::size_t VulkanRenderer::drawPassDraws(VkCommandBuffer commands, const PassDraws& draws, const BatchPipelines& pipelines) const {
    if (draws.groups == nullptr) {
        return drawBatches(commands, *draws.batches, pipelines);
    }

    const CullDrawOrder& order = draws.groups->drawOrder;
    BatchState state{pipelines};
    std::size_t calls = 0;
    const bool byClusters = draws.meshTasks != VK_NULL_HANDLE && pipelines.meshPlain != VK_NULL_HANDLE;

    if (order.pooled > 0 && !byClusters) {
        bindPools(commands, pipelines.previousShapes);
    }

    // Each style's pooled groups: as the surviving mesh clusters, one mesh shader draw a style and list drawn (its run of
    // the list, which the mesh shader finds by the style and list pushed), or as the groups, one multi-draw a style.
    BatchPipelines meshPipelines = pipelines;
    meshPipelines.plain = pipelines.meshPlain;
    meshPipelines.cutOut = pipelines.meshCutOut;
    BatchState meshState{meshPipelines};

    // Drawn by clusters, every style: its run may hold placed plants' clusters with none of the frame's draws (an empty
    // run's indirect draw launches nothing).
    for (std::size_t run = 0; run < cullStyles; ++run) {
        if (order.runCount[run] == 0 && !byClusters) {
            continue;
        }

        if (byClusters) {
            meshState.use(commands, (run & 2) != 0, (run & 1) != 0);
            for (std::uint32_t list = 0; list < MESH_CLUSTER_LISTS; ++list) {
                if ((draws.meshLists & (1u << list)) == 0) {
                    continue;
                }

                const std::uint32_t drawn[3] = {static_cast<std::uint32_t>(run), list, draws.farLeafTest};
                vkCmdPushConstants(commands, pipelines.meshLayout, VK_SHADER_STAGE_MESH_BIT_EXT, MESH_CLUSTER_PUSH_OFFSET, sizeof(drawn), drawn);
                vkCmdDrawMeshTasksIndirectEXT(commands, draws.meshTasks, (list * MESH_CLUSTER_STYLES + run) * 3 * sizeof(std::uint32_t), 1,
                                              3 * sizeof(std::uint32_t));
            }
        } else {
            state.use(commands, (run & 2) != 0, (run & 1) != 0);
            vkCmdDrawIndexedIndirectCount(commands, draws.packed, (VkDeviceSize{draws.commandFirst} + order.runFirst[run]) * sizeof(GpuDrawCommand),
                                          draws.counts, (draws.countOffset + run) * sizeof(std::uint32_t), order.runCount[run], sizeof(GpuDrawCommand));
        }

        ++calls;
    }

    // The late list's depth only: everything else was in the early list's prepass.
    if (byClusters && draws.meshOnly) {
        return calls;
    }

    for (std::size_t position = order.pooled; position < order.order.size(); ++position) {
        const std::uint32_t group = order.order[position];
        const CullGroupStyle& style = draws.groups->styles[group];
        state.use(commands, style.cutOut, style.doubleSided);
        bindMesh(commands, style.mesh, pipelines.previousShapes);
        vkCmdDrawIndexedIndirect(commands, draws.commands, (VkDeviceSize{draws.commandFirst} + group) * sizeof(GpuDrawCommand), 1, sizeof(GpuDrawCommand));
        ++calls;
    }

    return calls;
}

/*
* A placed plants' view (render/gpu/placed_drawing.h): every group's command drawn, empty or not (a few hundred, cheap
* on the GPU, and their count is known without the GPU's), each style's run by one multi-draw from the shared mesh
* buffer.
*/
std::size_t VulkanRenderer::drawPlacedDraws(VkCommandBuffer commands, const BatchPipelines& pipelines, std::optional<std::uint32_t> view) const {
    if (!framePlaced || !view) {
        return 0;
    }

    // The camera's (view 0) are its mesh clusters' this frame, drawn with the frame's draws (drawPassDraws).
    if (*view == 0 && framePlacedByClusters) {
        return 0;
    }

    const VulkanPlacedDrawing::Draws placed = placedDrawing->draws(*framePlaced, *view);
    const CullDrawOrder& order = *placed.order;
    BatchState state{pipelines};
    std::size_t calls = 0;
    bindPools(commands, pipelines.previousShapes);

    for (std::size_t run = 0; run < cullStyles; ++run) {
        if (order.runCount[run] == 0) {
            continue;
        }

        state.use(commands, (run & 2) != 0, (run & 1) != 0);
        vkCmdDrawIndexedIndirect(commands, placed.commands, placed.offset + VkDeviceSize{order.runFirst[run]} * sizeof(GpuDrawCommand), order.runCount[run],
                                 sizeof(GpuDrawCommand));
        ++calls;
    }

    return calls;
}

void VulkanRenderer::setPlacedViews(const GpuCameraCull& camera, const std::vector<GpuCameraCull>& faces, const std::vector<int>& faceNumbers,
                                    ShadowDraws& shadowDraws, const std::optional<GpuCameraCull>& virtualShadowView, std::uint32_t frameIndex) {
    std::vector<GpuCameraCull> asked{camera};
    std::vector<std::string> names{"Camera"};
    const auto add = [&](const GpuCameraCull& view, std::string name) {
        asked.push_back(view);
        names.push_back(std::move(name));
        return static_cast<std::uint32_t>(asked.size() - 1);
    };

    for (std::size_t face = 0; face < faces.size(); ++face) {
        placedViewNumbers.faces.at(static_cast<std::size_t>(faceNumbers[face])) = add(faces[face], "Probe face " + std::to_string(faceNumbers[face]));
    }

    // A tile keeping its movers apart draws its casters only when its still copy is redrawn; placed plants never move.
    for (std::size_t tile = 0; tile < shadowDraws.tiles.size(); ++tile) {
        ShadowTileDraw& drawing = shadowDraws.tiles[tile];

        if (!drawing.tile->separateMovers || drawing.still) {
            drawing.placedView = add(shadowDraws.views[tile], "Shadow tile " + std::to_string(tile));
        }
    }

    if (virtualShadowView) {
        placedViewNumbers.virtualShadow = add(*virtualShadowView, "Virtual shadow casters");
    }

    placedDrawing->setViews(asked, std::move(names), frameIndex);
}

/*
* Handles are indices into the same numbering the AssetManager uses, so finding the GPU copy is one array access. A
* deforming mesh binds its current shape; with previousShape, its last frame's too (the same buffer for every other mesh).
*/
const MeshPlacement& VulkanRenderer::bindMesh(VkCommandBuffer commands, MeshHandle meshHandle, bool previousShape) const {
    if (!meshHandle.isValid() || meshHandle.index >= meshes.size()) {
        throw std::out_of_range("Mesh handle has not been uploaded");
    }

    const VulkanMesh& mesh = *meshes[meshHandle.index];
    const VkBuffer vertexBuffer = mesh.getVertexBuffer();
    const VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(commands, 0, 1, &vertexBuffer, &offset);

    if (previousShape) {
        const VkBuffer previousBuffer = mesh.getPreviousVertexBuffer();
        vkCmdBindVertexBuffers(commands, 1, 1, &previousBuffer, &offset);
    }
    vkCmdBindIndexBuffer(commands, mesh.getIndexBuffer(), 0, VK_INDEX_TYPE_UINT32);
    return mesh.getPlacement();
}

void VulkanRenderer::bindPools(VkCommandBuffer commands, bool previousShape) const {
    const VkBuffer vertexBuffer = meshPool->getVertices();
    const VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(commands, 0, 1, &vertexBuffer, &offset);

    if (previousShape) {
        vkCmdBindVertexBuffers(commands, 1, 1, &vertexBuffer, &offset);
    }

    vkCmdBindIndexBuffer(commands, meshPool->getIndices(), 0, VK_INDEX_TYPE_UINT32);
}

bool VulkanRenderer::pooledMesh(MeshHandle mesh) const {
    return meshes.at(mesh.index)->getPlacement().pooled;
}
