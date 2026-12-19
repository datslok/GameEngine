#include "render/vulkan/vulkan_renderer.h"
#include "render/gpu/shadow_cache.h"
#include "render/gpu/shadow_culling.h"
#include "scene/culling.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

std::string VulkanRenderer::compareCulling() {
    cullCompareAsked = true;
    return cullCompareReport;
}

std::string VulkanRenderer::compareBones() {
    bonesCompareAsked = true;
    return bonesCompareReport;
}

/*
* The bones pass's counts kept for F4 (none from a frame that posed nothing); a frame read back for bones-compare
* checked against the CPU: the plants its swaying views' read-back lists want, its trees and poses (before the placed
* drawing's collect lets its read-back go).
*/
void VulkanRenderer::takeBonePoses(std::uint32_t frameIndex) {
    std::optional<VulkanBonePosing::Collected> collected = bonePosing->collect(frameIndex);
    const std::optional<VulkanLianaTrees::Collected> lianas = lianaTrees->collect(frameIndex);

    if (!collected) {
        lastBones.reset();
        return;
    }

    if (bonesCompare && bonesCompare->frameIndex == frameIndex) {
        const std::optional<VulkanPlacedDrawing::ReadBack> placed = placedDrawing->readBack(frameIndex);

        if (placed && !collected->poses.empty()) {
            const std::vector<BoneWanted> wanted =
                boneWantedPlants(*placed->table, placed->commands, placed->entries, bonesCompare->views, placed->plants, bonePosing->getTables().skeletons,
                                 bonesCompare->screen);
            bonesCompareReport = describeBoneComparison(compareBonePoses(wanted, collected->posedTrees, collected->poses, bonePosing->getTables(), placed->plants,
                                                                         bonesCompare->motion, bonesCompare->seconds, bonesCompare->previousSeconds));

            // The lianas' anchors' plants against the CPU's lookup on the same plants and counts.
            if (lianas) {
                bonesCompareReport += "\n" + describeLianaTreeComparison(compareLianaTrees(bonesCompare->lianas, lianas->found, lianas->tables, placed->plants,
                                                                                          lianas->counts, bonesCompare->eye, bonesCompare->fadeEnd));
            }
        } else {
            bonesCompareReport = "Bones: the frame's placed lists or poses were not read back.";
        }

        bonesCompare.reset();
    }

    // Kept for this frame's cluster-compare, when it has one.
    if (meshClusterCompares.at(frameIndex) && !collected->poses.empty()) {
        clusterCompareBones = ClusterCompareBones{std::move(collected->posedTrees), std::move(collected->poses)};
    }

    collected->posedTrees.clear();
    collected->poses.clear();
    lastBones = std::move(collected);
}

std::string VulkanRenderer::compareMeshClusters() {
    clusterCompareAsked = true;
    return clusterCompareReport;
}

double VulkanRenderer::getMeshClusterBuildSeconds() const {
    return meshClusterBuildSeconds;
}

/*
* The totals kept for F4. A frame compared culls again on the CPU from what the GPU read: its own copy of the view,
* groups, order, records and instances, the camera culling's commands and list read back from the same frame, the
* placed plants' commands, entries and slots read back with it, and the pool's cluster records; pairs near an edge may
* differ either way.
*/
void VulkanRenderer::takeMeshClusterCull(const VulkanMeshClusterCulling::Collected& culled, const VulkanCameraCulling::Collected* cameraCulled,
                                         std::uint32_t frameIndex) {
    lastMeshClusters = culled;
    std::optional<MeshClusterCompare>& compare = meshClusterCompares.at(frameIndex);

    if (!compare || !culled.itemsRead || cameraCulled == nullptr || !cameraCulled->lists || cameraCulled->mainCommands.empty()) {
        compare.reset();
        return;
    }

    MeshClusterTables tables{cameraCulled->mainCommands[0], compare->order, compare->groups, cameraCulled->mainEntries[0],
                             compare->instances, compare->records, meshPool->getClusterRecords()};
    compare->lianaMotions = lianaTrees->collectMotions(frameIndex);
    tables.lianas = compare->lianas;
    tables.lianaMotions = compare->lianaMotions;
    tables.terrainPatches = compare->terrainPatches;
    tables.terrainHeights = compare->terrainHeights.get();

    // The placed plants' pairs from the same frame's placed drawing, read back (the camera's commands first).
    if (compare->placed) {
        const std::optional<VulkanPlacedDrawing::ReadBack> placed = placedDrawing->readBack(frameIndex);

        if (!placed) {
            compare.reset();
            return;
        }

        tables.placed = MeshClusterPlacedTables{placed->commands.first(placed->table->groups.size()), placed->table->groups, placed->entries,
                                                compare->placedParts, placed->table->parts, placed->plants};
    }

    // The trees posed that frame, read back with it: each plant's tree rebuilt from the trees' plants and the frame's stamp.
    std::vector<std::uint32_t> plantTrees;

    if (compare->placed && clusterCompareBones && compare->boneStamp != 0) {
        plantTrees = bonePlantTreesOf(clusterCompareBones->trees, compare->boneStamp, tables.placed.plants.size());
        tables.bones = BoneCullTables{plantTrees, clusterCompareBones->trees, clusterCompareBones->poses, compare->twigBindings, compare->boneStamp};
    }

    // With occlusion the GPU's two lists together against the CPU's frustum and facing alone: the GPU may lack pairs
    // (hidden), never add them.
    const MeshClusterList cpu = cullMeshClustersOnCpu(tables, compare->view, meshClusterCulling->getRoom());
    std::vector<GpuMeshClusterItem> gpu = culled.items[MESH_CLUSTER_EARLY];
    gpu.insert(gpu.end(), culled.items[MESH_CLUSTER_LATE].begin(), culled.items[MESH_CLUSTER_LATE].end());
    const MeshClusterComparison comparison = compareMeshClusterLists(gpu, cpu.items, [&](const GpuMeshClusterItem& item) {
        return nearAMeshClusterEdge(tables, item, compare->view);
    });
    const std::uint32_t kept = culled.totals[MESH_CLUSTER_EARLY][MESH_CLUSTER_TOTAL_KEPT] + culled.totals[MESH_CLUSTER_LATE][MESH_CLUSTER_TOTAL_KEPT];
    clusterCompareReport = describeMeshClusterComparison(comparison, culled.totals[MESH_CLUSTER_EARLY][MESH_CLUSTER_TOTAL_TESTED], kept, culled.occlusion);
    compare.reset();
}

std::string VulkanRenderer::comparePlacement() {
    const std::string placed = placedDrawing->compare();
    const std::string cells = planting->compare();
    return placed.empty() ? cells : cells + '\n' + placed;
}

/*
* A finished frame's GPU culling: F4's counts from its counts and commands (each group's triangles, cut-outs apart; the
* probe faces' triangles; the shadow tiles' casters drawn and left out), and when it was compared, every list against
* the CPU's of the same frame, differences near an edge told apart.
*/
void VulkanRenderer::takeCameraCull(const VulkanCameraCulling::Collected& culled, std::uint32_t frameIndex) {
    const std::vector<CullGroupStyle>& styles = cullFrameStyles.at(frameIndex);
    const std::vector<CullViewKind>& kinds = cullFrameViews.at(frameIndex);
    lastCameraCull = CameraCullCounts{};

    if (culled.counts.empty() || culled.mainCommands.empty()) {
        return;
    }

    lastCameraCull.drawn = culled.counts[0].values[CAMERA_CULL_COUNT_DRAWN];

    for (std::size_t slot = 0; slot < meshLevelSlots; ++slot) {
        lastCameraCull.levels[slot] = culled.counts[0].values[slot];
    }

    for (std::size_t view = 0; view < culled.mainCommands.size(); ++view) {
        const CullViewKind kind = view > 0 && view - 1 < kinds.size() ? kinds[view - 1] : CullViewKind{};

        // The sun's virtual shadow casters: the draws it took, whose clusters its own passes cull.
        if (kind.virtualShadow) {
            lastCameraCull.virtualShadowDraws = culled.counts[view].values[CAMERA_CULL_COUNT_DRAWN];
            continue;
        }

        // A shadow tile's casters: its still ones only where they were drawn, its moved ones always.
        if (kind.shadow) {
            const std::size_t still = kind.shadowStill ? culled.counts[view].values[CAMERA_CULL_COUNT_DRAWN] : 0;
            const std::size_t moved = culled.counts[view].values[CAMERA_CULL_COUNT_MOVING];
            const std::size_t taken = culled.counts[view].values[CAMERA_CULL_COUNT_DRAWN] + moved;
            lastCameraCull.shadowDrawn += still + moved;
            lastCameraCull.shadowCulled += cullFrameDraws.at(frameIndex) - std::min(taken, cullFrameDraws.at(frameIndex));
            continue;
        }

        for (std::size_t group = 0; group < culled.mainCommands[view].size() && group < styles.size(); ++group) {
            const GpuDrawCommand& command = culled.mainCommands[view][group];
            const std::size_t triangles = static_cast<std::size_t>(command.indexCount / 3) * command.instanceCount;

            if (view == 0) {
                lastCameraCull.triangles += triangles;
                lastCameraCull.cutOutTriangles += styles[group].cutOut ? triangles : 0;
            } else if (kind.capture >= 0 && kind.capture < cubeFaceCount) {
                lastCameraCull.probeTriangles += triangles;
            }
        }
    }

    std::optional<CullCompare>& compare = cullCompares.at(frameIndex);

    if (!compare || !culled.lists) {
        return;
    }

    std::vector<NamedCullComparison> lists;

    for (const CullCompare::List& list : compare->lists) {
        if (list.view >= compare->views.size() || list.view >= culled.mainEntries.size()) {
            continue;
        }

        const GpuCameraCull& record = compare->views[list.view];
        const auto nearEdge = [&compare, &record](std::uint32_t draw) {
            if (draw >= compare->records.size()) {
                return false;
            }

            const GpuCullRecord& drawRecord = compare->records[draw];
            return drawRecord.mesh < compare->levels.size() && nearACameraEdge(drawRecord, compare->levels[drawRecord.mesh], record);
        };

        const std::vector<GpuDrawCommand>& commands = list.second ? culled.motionCommands[list.view] : culled.mainCommands[list.view];
        const std::vector<std::uint32_t>& entries = list.second ? culled.motionEntries[list.view] : culled.mainEntries[list.view];
        lists.push_back(NamedCullComparison{list.name, compareCullList(styles, commands, entries, list.second ? record.motionBase : record.mainBase, list.cpu,
                                                                       nearEdge)});
    }

    cullCompareReport = describeCullComparison(lists);
    compare.reset();
}

/*
* cull-compare's reference, from the CPU's culling functions: the camera's opaque draws in view batched by mesh, each
* capture's in its own view, and each drawn shadow tile's casters (shadowTileCasters, split where it keeps its movers
* apart) without thinned marks, since shadow shaders thin nothing. Lists are numbered by their views as culled.
*/
VulkanRenderer::CullCompare VulkanRenderer::cpuReferenceLists(const FrameDescription& description, const CameraCullFrame& table,
                                                              const std::vector<GpuCameraCull>& views, const Frustum& cameraFrustum, const LevelView& cameraLevels,
                                                              const std::vector<CaptureCull>& captures, const ShadowDraws& shadowDraws,
                                                              const LevelOfDetailSettings& levelSettings) const {
    const std::vector<DrawItem>& draws = description.draws;
    const std::vector<std::size_t> visible = opaqueDraws(draws, visibleDraws(draws, cameraFrustum));
    CullCompare compare{{{0, false, "Camera", batchByMesh(draws, visible, 0, &cameraLevels)}}, views,
                        {table.stillRecords.begin(), table.stillRecords.end()}, table.meshLevels};
    compare.records.insert(compare.records.end(), table.movingRecords.begin(), table.movingRecords.end());

    for (std::size_t view = 0; view < captures.size(); ++view) {
        const CaptureCull& capture = captures[view];
        const std::vector<std::size_t> inView = opaqueDraws(draws, visibleDraws(draws, capture.view.frustum));
        compare.lists.push_back(CullCompare::List{static_cast<std::uint32_t>(view + 1), false,
                                                  capture.capture < cubeFaceCount ? "Probe face " + std::to_string(capture.capture) : std::string{"Mirror"},
                                                  batchByMesh(draws, inView, 0, &capture.view.levels)});
    }

    const std::uint32_t firstShadowView = static_cast<std::uint32_t>(1 + captures.size());

    for (std::size_t tile = 0; tile < shadowDraws.tiles.size(); ++tile) {
        const ShadowTile& shadowTile = *shadowDraws.tiles[tile].tile;
        const std::vector<std::size_t> found = shadowTileCasters(draws, castersInReach(draws, shadowTile.reach), shadowTile);
        const ShadowCasterSplit split = shadowTile.separateMovers ? splitMovingCasters(draws, found) : ShadowCasterSplit{found, {}};
        const LevelView tileLevels = tileLevelView(shadowTile, levelSettings);
        const std::uint32_t view = firstShadowView + static_cast<std::uint32_t>(tile);
        const std::string name = "Shadow tile " + std::to_string(tile);
        BatchedDraws still = batchByMesh(draws, split.still, 0, &tileLevels);
        BatchedDraws moved = batchByMesh(draws, split.moving, 0, &tileLevels);
        still.marks.clear();
        moved.marks.clear();
        compare.lists.push_back(CullCompare::List{view, false, name, std::move(still)});
        compare.lists.push_back(CullCompare::List{view, true, name + " movers", std::move(moved)});
    }

    return compare;
}
