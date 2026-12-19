#include "render/vulkan/vulkan_renderer.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

void VulkanRenderer::setClothWork(std::vector<ClothWork> work, float alpha) {
    if (recording) {
        throw std::logic_error("Hand over cloth work between frames");
    }
    for (const ClothWork& each : work) {
        if (each.cloth == nullptr) {
            throw std::invalid_argument("Cloth work needs its cloth");
        }
        if (each.mesh.isValid() && (each.mesh.index >= meshes.size() || !meshes[each.mesh.index]->isDeforming() || each.topology == nullptr)) {
            throw std::invalid_argument("A GPU cloth's mesh must be an uploaded deforming mesh with its topology");
        }
    }
    clothWork = std::move(work);
    clothAlpha = alpha;
}

void VulkanRenderer::setClothPassTiming(bool measure) {
    clothPassTiming = measure;
}

std::vector<ClothReadback> VulkanRenderer::takeClothReadbacks() {
    return std::exchange(clothReadbacks, {});
}

void VulkanRenderer::collectClothReadbacks() {
    for (auto& [key, entry] : gpuCloths) {
        if (entry.readbackPending[frameIndex]) {
            entry.readbackPending[frameIndex] = false;
            clothReadbacks.push_back(ClothReadback{key, entry.cloth->readPositions(frameIndex), entry.cloth->readVelocities(frameIndex)});
        }
    }
}

/*
* A cloth that is gone, or must be uploaded again, may still be read by frames in flight, so the GPU is waited for
* first: this happens only when a cloth appears, disappears or changes its points or pins, never frame to frame. Each
* cloth then runs its ticks into this frame in flight's slot, shapes its mesh into the slot showShapes advanced and asks
* for its points back.
*/
void VulkanRenderer::runCloths(VkCommandBuffer commands) {
    const auto listed = [&](std::uint64_t key) {
        return std::any_of(clothWork.begin(), clothWork.end(), [key](const ClothWork& work) { return work.key == key; });
    };
    const auto stale = [&](const ClothWork& work) {
        const auto found = gpuCloths.find(work.key);
        return found != gpuCloths.end() &&
               (found->second.cloth->getPointCount() != work.cloth->particles.size() || found->second.cloth->getPinCount() != work.cloth->pins.size() ||
                !(found->second.mesh == work.mesh));
    };

    const bool dropping = std::any_of(gpuCloths.begin(), gpuCloths.end(), [&](const auto& entry) { return !listed(entry.first); });
    if (dropping || std::any_of(clothWork.begin(), clothWork.end(), stale)) {
        device.waitIdle();
        std::erase_if(gpuCloths, [&](const auto& entry) { return !listed(entry.first); });
        for (const ClothWork& work : clothWork) {
            if (stale(work)) {
                gpuCloths.erase(work.key);
            }
        }
    }

    if (!clothWork.empty() && !clothPipelines) {
        clothPipelines = std::make_unique<VulkanClothPipelines>(device);
        clothFields = std::make_unique<VulkanClothFields>(device);
    }

    // Before any cloth records: a new field body waits for the GPU and replaces the fields' buffer the sets bind.
    ClothFields wanted;
    for (const ClothWork& work : clothWork) {
        for (const ClothTickCommands& tick : work.ticks) {
            wanted.insert(wanted.end(), tick.fields.begin(), tick.fields.end());
        }
    }
    if (!wanted.empty()) {
        clothFields->hold(uploads, wanted);
    }

    ClothPassStamps* stamps = nullptr;
    if (clothPassTiming && !clothWork.empty() && device.getTimestampValidBits() > 0) {
        if (!clothStamps) {
            clothStamps = std::make_unique<ClothPassStamps>(device, maxFramesInFlight);
        }
        stamps = clothStamps.get();
        stamps->begin(commands, frameIndex);
    }

    std::uint32_t& ticksRun = frames[frameIndex].clothTicks;
    ticksRun = 0;
    for (const ClothWork& work : clothWork) {
        ticksRun = std::max(ticksRun, static_cast<std::uint32_t>(work.ticks.size()));
        GpuCloth& entry = gpuCloths[work.key];
        if (!entry.cloth) {
            entry.cloth = std::make_unique<VulkanCloth>(device, *clothPipelines, uploads, *work.cloth, maxFramesInFlight);
            entry.mesh = work.mesh;
            if (work.mesh.isValid()) {
                entry.cloth->attachShape(uploads, *work.topology, *meshes[work.mesh.index]);
            }
        }

        entry.cloth->recordTicks(commands, work.ticks, frameIndex, stamps, clothFields.get());
        if (work.mesh.isValid()) {
            if (const auto slot = gpuShapeSlots.find(work.mesh.index); slot != gpuShapeSlots.end()) {
                entry.cloth->recordShape(commands, slot->second, clothAlpha, stamps);
            }
        }
        entry.cloth->recordReadback(commands, frameIndex, stamps);
        entry.readbackPending[frameIndex] = true;
    }
    clothWork.clear();
}
