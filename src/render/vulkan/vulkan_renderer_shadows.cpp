#include "render/vulkan/vulkan_renderer.h"
#include "render/gpu/gpu_depth_range.h"
#include "render/gpu/shadow_cache.h"
#include "render/gpu/shadow_culling.h"
#include "render/vulkan/render_pass.h"
#include "render/vulkan/vulkan_renderer_parts.h"
#include "scene/culling.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

/*
* Which shadow tiles to redraw, and what goes into each (render/gpu/shadow_culling.h), with no walk over every draw: each
* tile's needs come from the table's changes, the moving draws and its glass (from the table's glass list). A tile whose
* view and casters are what was drawn into it last keeps its contents (shadow caching). A tile drawn gets a view and
* room in the draw list for its casters (and, keeping its movers apart, its moved casters) for the GPU to fill.
*/
VulkanRenderer::ShadowDraws VulkanRenderer::prepareShadowDraws(const FrameDescription& description, std::vector<ShadowTile>& tiles, DrawListLayout& drawList,
                                                               bool colouredShadows, const LevelOfDetailSettings& levelSettings, const WindSettings* sway,
                                                               const CameraCullFrame& table, const PlantedShadowChanges& planted) {
    const std::size_t listEntries = description.draws.size();
    ShadowDraws prepared;
    prepared.tileGlass.assign(tiles.size(), false);

    for (std::size_t tileIndex = 0; tileIndex < tiles.size(); ++tileIndex) {
        ShadowTile& tile = tiles[tileIndex];

        if (tile.size == 0) {
            ++stats.shadowTilesSkipped;
            continue;
        }

        const Frustum view = Frustum::fromClipMatrix(tile.matrix, ClipDepth::OneToZero);
        const std::vector<std::size_t> glass =
            colouredShadows ? castersAtLeast(description.draws, shadowCasters(description.draws, glassInReach(description.draws, table.glass, tile.reach), view),
                                             tile.smallestCaster)
                            : std::vector<std::size_t>{};
        prepared.tileGlass[tileIndex] = !glass.empty();

        // The nearest cascade, and a lamp reaching the swaying ground, redraw every frame while things sway: anything in
        // them might.
        const bool sways = sway != nullptr && tileSways(tile.sunCascade, tile.reach.centre, tile.reach.radius, cameraOrigin, *sway);

        // A tile a mover reaches keeps its still casters in their own copy (keepsMoversApart); a new copy is drawn whole.
        tile.separateMovers = keepsMoversApart(tile, table, sways, stillShadowOf(tile) != nullptr);
        StillShadowCopy* stillCopy = nullptr;
        bool newCopy = false;

        if (tile.separateMovers) {
            std::tie(stillCopy, newCopy) = ensureStillShadow(tile);
        }

        ShadowTileNeeds needs = shadowTileNeeds(tile, levelSettings, table, description.draws, glass, sways, shadowFrame, shadowMemory, planted);
        needs.redraw = needs.redraw || newCopy;

        if (stillCopy != nullptr) {
            std::vector<ShadowPatch>& patches = prepared.nextMoverPatches.emplace_back(stillCopy, std::vector<ShadowPatch>{}).second;

            for (std::size_t index : needs.movers.moving) {
                if (const std::optional<ShadowPatch> patch = shadowPatch(tile, description.draws[index].bounds)) {
                    patches.push_back(*patch);
                }
            }
        }

        if (!needs.redraw && needs.movers.moving.empty() && (stillCopy == nullptr || stillCopy->moverPatches.empty())) {
            ++stats.shadowTilesCached;
            continue;
        }

        ShadowTileDraw drawing{&tile, BatchedDraws{}, needs.key, needs.redraw, {}, sways, PassDraws{}, PassDraws{}, std::nullopt, stillCopy};

        if (needs.redraw && !glass.empty()) {
            drawing.glass = batchByMesh(description.draws, glass, drawList.size(), nullptr);
            const std::vector<std::uint32_t> entries(drawing.glass.order.begin(), drawing.glass.order.end());
            drawList.append(entries);
        }

        // What to copy back from the still copy: all of it after a redraw, else where movers were and are.
        if (stillCopy != nullptr) {
            if (needs.redraw) {
                drawing.restore.push_back(ShadowPatch{tile.x, tile.y, tile.size, tile.size});
            } else {
                const std::vector<ShadowPatch>& next = prepared.nextMoverPatches.back().second;
                drawing.restore = stillCopy->moverPatches;
                drawing.restore.insert(drawing.restore.end(), next.begin(), next.end());
            }
        }

        // The tile's lists' regions, room for every draw each; one only, unless it keeps its moved casters apart.
        GpuCameraCull tileView = needs.view;
        tileView.mainBase = drawList.reserve(listEntries);
        tileView.motionBase = tile.separateMovers ? drawList.reserve(listEntries) : tileView.mainBase;

        prepared.views.push_back(tileView);
        prepared.tiles.push_back(std::move(drawing));
    }

    return prepared;
}

VulkanRenderer::StillShadowCopy* VulkanRenderer::stillShadowOf(const ShadowTile& tile) {
    const auto found = stillShadows.find({tile.x, tile.y});
    return found != stillShadows.end() && found->second.size == tile.size ? &found->second : nullptr;
}

/*
* A still copy is drawn into as a depth target and copied from; nothing reads it as a texture. A new one starts
* undefined, so its tile is drawn whole before anything is copied from it (the caller redraws it). Replacing one at
* another size waits for the GPU, which may still be copying from the old one.
*/
std::pair<VulkanRenderer::StillShadowCopy*, bool> VulkanRenderer::ensureStillShadow(const ShadowTile& tile) {
    if (StillShadowCopy* existing = stillShadowOf(tile)) {
        return {existing, false};
    }

    StillShadowCopy& copy = stillShadows[{tile.x, tile.y}];

    if (copy.size != 0) {
        device.waitIdle();
    }

    ImageDescription description;
    description.format = depthFormat;
    description.width = tile.size;
    description.height = tile.size;
    description.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    description.aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    description.name = "Still shadow";
    copy.image = VulkanImage{device, description};
    copy.size = tile.size;
    copy.moverPatches.clear();
    return {&copy, true};
}

/*
* The shadow maps, one tile per view (the viewport picks the tile), depth only: each redrawn tile is first reset to the
* far depth, then its casters drawn, one instanced draw per mesh. When nothing changed there is no pass at all.
*
* A tile keeping its movers apart (the far shadow map, a cascade a mover reached) works in three steps: its still casters drawn into its still copy
* when they changed (its own pass, cleared to the far depth); the restore patches copied from the still copy into the
* atlas (one copy, a region each); and in the atlas's pass, no reset, only its movers drawn over the patches.
*
* Barriers: the still copy from being copied from (or nothing yet) to a depth target, its old contents discarded, and
* then to being copied from; the atlas from being read by last frame's fragment shaders to being copied into (its
* contents kept) and then a depth target (kept: only some tiles are redrawn), and back to being read once the tiles are
* drawn, before the main pass samples it.
*/
void VulkanRenderer::drawShadows(FrameContext& frame, const ShadowDraws& shadowDraws, VkDescriptorSet sceneSet) {
    for (const auto& [copy, patches] : shadowDraws.nextMoverPatches) {
        copy->moverPatches = patches;
    }

    if (shadowDraws.tiles.empty()) {
        return;
    }

    const VkCommandBuffer commands = frame.commands;

    for (const ShadowTileDraw& drawing : shadowDraws.tiles) {
        const ShadowTile& tile = *drawing.tile;

        if (!tile.separateMovers) {
            continue;
        }

        VulkanImage& stillShadow = drawing.stillCopy->image;

        if (drawing.still) {
            stillShadow.transition(commands, ImageState::DepthTarget, ImageContents::Discard);
            const DepthAttachment target{stillShadow.getView(), VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE, gpuFarDepth};
            beginRendering(commands, {tile.size, tile.size}, nullptr, &target);
            renderingOpen = true;
            bindScene(commands, *sceneLayout, bindlessTextures->getSet(), sceneSet);
            const GpuShadowView view = packShadowView(tile.matrix, tile.clipPlane, tile.lightPlace, drawing.sways);
            vkCmdPushConstants(commands, sceneLayout->getPipelineLayout(), VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(view), &view);
            const BatchPipelines casting{shadowPipeline->get(), shadowCutOutPipeline->get(), VK_CULL_MODE_NONE};
            stats.shadowDrawCalls += drawPassDraws(commands, drawing.casterDraws, casting);
            stats.shadowDrawCalls += drawPlacedDraws(commands, casting, drawing.placedView);
            vkCmdEndRendering(commands);
            renderingOpen = false;
        }

        if (drawing.restore.empty()) {
            continue;
        }

        std::vector<VkImageCopy> regions;
        regions.reserve(drawing.restore.size());

        for (const ShadowPatch& patch : drawing.restore) {
            VkImageCopy region{};
            region.srcSubresource = VkImageSubresourceLayers{VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
            region.dstSubresource = region.srcSubresource;
            region.srcOffset = VkOffset3D{static_cast<std::int32_t>(patch.x - tile.x), static_cast<std::int32_t>(patch.y - tile.y), 0};
            region.dstOffset = VkOffset3D{static_cast<std::int32_t>(patch.x), static_cast<std::int32_t>(patch.y), 0};
            region.extent = VkExtent3D{patch.width, patch.height, 1};
            regions.push_back(region);
        }

        stillShadow.transition(commands, ImageState::TransferSource);
        shadowAtlas.transition(commands, ImageState::TransferDestination);
        vkCmdCopyImage(commands, stillShadow.get(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, shadowAtlas.get(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       static_cast<std::uint32_t>(regions.size()), regions.data());
    }

    shadowAtlas.transition(commands, ImageState::DepthTarget);

    const DepthAttachment atlas{shadowAtlas.getView(), VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE, gpuFarDepth};
    beginRendering(commands, {shadowLayout.size().width, shadowLayout.size().height}, nullptr, &atlas);
    renderingOpen = true;

    // The reset and the shadow pipelines share the scene's layout, so the sets stay bound across both.
    bindScene(commands, *sceneLayout, bindlessTextures->getSet(), sceneSet);

    for (const ShadowTileDraw& drawing : shadowDraws.tiles) {
        const ShadowTile& tile = *drawing.tile;
        ++stats.shadowTilesDrawn;

        setViewport(commands, static_cast<float>(tile.x), static_cast<float>(tile.y), static_cast<float>(tile.size), static_cast<float>(tile.size));

        // A tile keeping its movers apart was filled from its still copy above: no reset, no still casters here.
        if (!tile.separateMovers) {
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowClearPipeline->get());
            drawFullScreenTriangle(commands);
        }

        // The tile's view goes to the shadow pipelines too: they share the scene's layout, so the push constants carry over.
        const GpuShadowView view = packShadowView(tile.matrix, tile.clipPlane, tile.lightPlace, drawing.sways);
        vkCmdPushConstants(commands, sceneLayout->getPipelineLayout(), VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(view), &view);

        const BatchPipelines casting{shadowPipeline->get(), shadowCutOutPipeline->get(), VK_CULL_MODE_NONE};

        if (!tile.separateMovers) {
            stats.shadowDrawCalls += drawPassDraws(commands, drawing.casterDraws, casting);
            stats.shadowDrawCalls += drawPlacedDraws(commands, casting, drawing.placedView);
        }

        // Only a tile keeping them apart has a list of its moved casters.
        if (tile.separateMovers) {
            stats.shadowDrawCalls += drawPassDraws(commands, drawing.moverDraws, casting);
        }

        if (drawing.still) {
            shadowMemory.remember(tile, drawing.signature);
        }
    }

    vkCmdEndRendering(commands);
    renderingOpen = false;
    shadowAtlas.transition(commands, ImageState::DepthFragmentRead);
}

/*
* The coloured shadow maps (render/gpu/transparency.h): each redrawn tile holding glass has its square reset (a white
* tint, no glass) and its panes drawn, each multiplying its share of the light into the tint and keeping the nearest
* glass depth. After the solid tiles: the glass shader reads the atlas's depths to leave out glass hidden behind them.
* No pass at all when no redrawn tile holds glass.
*
* Barriers: the maps go from being read by last frame's fragment and compute shaders to being colour targets (their
* contents kept: only some squares are redrawn), and back to being read before the fog's grid and the main pass.
*/
void VulkanRenderer::drawGlassShadows(FrameContext& frame, const ShadowDraws& shadowDraws, VkDescriptorSet sceneSet) {
    const bool anyGlass = std::any_of(shadowDraws.tiles.begin(), shadowDraws.tiles.end(),
                                      [](const ShadowTileDraw& drawing) { return !drawing.glass.batches.empty(); });

    if (!anyGlass) {
        return;
    }

    const VkCommandBuffer commands = frame.commands;
    glassShadowTint.transition(commands, ImageState::ColourTarget);
    glassShadowDepth.transition(commands, ImageState::ColourTarget);

    const std::array<ColourAttachment, 2> maps{ColourAttachment{glassShadowTint.getView(), VK_ATTACHMENT_LOAD_OP_LOAD},
                                               ColourAttachment{glassShadowDepth.getView(), VK_ATTACHMENT_LOAD_OP_LOAD}};
    beginRendering(commands, {glassMapSize.width, glassMapSize.height}, maps, nullptr);
    renderingOpen = true;
    bindScene(commands, *sceneLayout, bindlessTextures->getSet(), sceneSet);

    for (const ShadowTileDraw& drawing : shadowDraws.tiles) {
        if (drawing.glass.batches.empty()) {
            continue;
        }

        const ShadowTile square = glassMapSquare(*drawing.tile);
        setViewport(commands, static_cast<float>(square.x), static_cast<float>(square.y), static_cast<float>(square.size), static_cast<float>(square.size));

        // The square reset to no glass: a white tint, the far depth.
        std::array<VkClearAttachment, 2> resets{};
        resets[0].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        resets[0].colorAttachment = 0;
        resets[0].clearValue.color = VkClearColorValue{{1.0f, 1.0f, 1.0f, 1.0f}};
        resets[1].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        resets[1].colorAttachment = 1;
        resets[1].clearValue.color = VkClearColorValue{{gpuFarDepth, 0.0f, 0.0f, 0.0f}};
        VkClearRect rect{};
        rect.rect = VkRect2D{{static_cast<std::int32_t>(square.x), static_cast<std::int32_t>(square.y)}, {square.size, square.size}};
        rect.layerCount = 1;
        vkCmdClearAttachments(commands, static_cast<std::uint32_t>(resets.size()), resets.data(), 1, &rect);

        const GpuShadowView view = packShadowView(drawing.tile->matrix, drawing.tile->clipPlane, drawing.tile->lightPlace);
        vkCmdPushConstants(commands, sceneLayout->getPipelineLayout(), VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(view), &view);
        drawBatches(commands, drawing.glass.batches, {glassShadowPipeline->get(), glassShadowPipeline->get(), VK_CULL_MODE_NONE});
    }

    vkCmdEndRendering(commands);
    renderingOpen = false;
    glassShadowTint.transition(commands, ImageState::SurfaceRead);
    glassShadowDepth.transition(commands, ImageState::SurfaceRead);
}
