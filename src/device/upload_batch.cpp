#include "finevk/device/upload_batch.hpp"
#include "finevk/device/buffer.hpp"
#include "finevk/device/command.hpp"
#include "finevk/device/logical_device.hpp"
#include "finevk/core/logging.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <unordered_set>

namespace finevk {

namespace {

// Keep a few blocks spare for the next burst, and give the rest back
constexpr size_t MAX_FREE_CHUNKS = 8;

// Copies start on this boundary in staging memory
constexpr VkDeviceSize STAGING_ALIGN = 16;

VkDeviceSize alignUp(VkDeviceSize v, VkDeviceSize a) {
    return (v + a - 1) & ~(a - 1);
}

}  // namespace

UploadBatchPtr UploadBatch::create(LogicalDevice* device, uint32_t frameSlots, VkDeviceSize chunkSize) {
    if (!device) {
        throw std::runtime_error("UploadBatch needs a device");
    }
    if (frameSlots == 0) {
        throw std::runtime_error("UploadBatch needs at least one frame slot");
    }
    auto batch = UploadBatchPtr(new UploadBatch());
    batch->device_ = device;
    batch->chunkSize_ = std::max<VkDeviceSize>(chunkSize, 64 * 1024);
    batch->slots_.resize(frameSlots);
    return batch;
}

UploadBatch::~UploadBatch() {
    clear();
}

UploadBatch::Chunk UploadBatch::takeChunk(VkDeviceSize size) {
    if (size <= chunkSize_ && !free_.empty()) {
        Chunk chunk = std::move(free_.back());
        free_.pop_back();
        chunk.used = 0;
        return chunk;
    }
    Chunk chunk;
    VkDeviceSize bytes = std::max(chunkSize_, size);
    chunk.buffer = Buffer::createStagingBuffer(device_, bytes);
    chunk.buffer->map();
    capacity_ += bytes;
    FINEVK_DEBUG(LogCategory::Core, "UploadBatch: new staging block, " +
        std::to_string(bytes / 1024) + " KiB");
    return chunk;
}

void UploadBatch::recycle(std::vector<Chunk>& chunks) {
    for (auto& chunk : chunks) {
        if (chunk.buffer->size() == chunkSize_ && free_.size() < MAX_FREE_CHUNKS) {
            chunk.used = 0;
            free_.push_back(std::move(chunk));
        } else {
            capacity_ -= chunk.buffer->size();
        }
    }
    chunks.clear();
}

void UploadBatch::copy(Buffer& dst, const void* data, VkDeviceSize size, VkDeviceSize dstOffset) {
    if (size == 0) return;
    if (!data) {
        throw std::runtime_error("UploadBatch::copy without data");
    }
    if (dstOffset + size > dst.size()) {
        throw std::runtime_error("UploadBatch::copy past the end of its buffer");
    }

    std::lock_guard<std::mutex> lock(mutex_);

    if (open_.empty() || alignUp(open_.back().used, STAGING_ALIGN) + size > open_.back().buffer->size()) {
        open_.push_back(takeChunk(size));
    }
    Chunk& chunk = open_.back();
    VkDeviceSize offset = alignUp(chunk.used, STAGING_ALIGN);
    std::memcpy(static_cast<uint8_t*>(chunk.buffer->mappedPtr()) + offset, data, size);
    chunk.used = offset + size;

    copies_.push_back({chunk.buffer.get(), &dst, VkBufferCopy{offset, dstOffset, size}});
    pendingBytes_ += size;
}

void UploadBatch::retire(std::function<void()> deleter) {
    if (!deleter) return;
    std::lock_guard<std::mutex> lock(mutex_);
    deleters_.push_back(std::move(deleter));
}

bool UploadBatch::empty() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return copies_.empty() && deleters_.empty();
}

size_t UploadBatch::pendingCopies() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return copies_.size();
}

VkDeviceSize UploadBatch::pendingBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pendingBytes_;
}

VkDeviceSize UploadBatch::stagingCapacity() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return capacity_;
}

void UploadBatch::recordLocked(CommandBuffer& cmd) {
    // Everything earlier on the queue (draws reading a buffer about to be
    // overwritten, earlier copies to it) finishes before these copies start
    VkMemoryBarrier before{};
    before.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    before.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    before.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd.handle(),
        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 1, &before, 0, nullptr, 0, nullptr);

    // Two copies to one buffer would otherwise be free to run in either order
    std::unordered_set<VkBuffer> written;
    written.reserve(copies_.size());
    for (const auto& c : copies_) {
        VkBuffer dst = c.dst->handle();
        if (!written.insert(dst).second) {
            VkMemoryBarrier waw{};
            waw.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
            waw.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            waw.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            vkCmdPipelineBarrier(cmd.handle(),
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                0, 1, &waw, 0, nullptr, 0, nullptr);
            written.clear();
            written.insert(dst);
        }
        vkCmdCopyBuffer(cmd.handle(), c.src->handle(), dst, 1, &c.region);
    }

    // Everything after reads what the copies wrote
    VkMemoryBarrier after{};
    after.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    after.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    after.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cmd.handle(),
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        0, 1, &after, 0, nullptr, 0, nullptr);

    copies_.clear();
    pendingBytes_ = 0;
}

void UploadBatch::record(CommandBuffer& cmd, uint32_t frameSlot) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (frameSlot >= slots_.size()) {
        throw std::runtime_error("UploadBatch::record: no such frame slot");
    }
    if (copies_.empty() && deleters_.empty()) return;

    // A barrier even with no copies: what's retired here may still be read by
    // the frame before, and the barrier makes this frame's fence cover it too
    recordLocked(cmd);

    Slot& slot = slots_[frameSlot];
    for (auto& chunk : open_) slot.chunks.push_back(std::move(chunk));
    open_.clear();
    for (auto& d : deleters_) slot.deleters.push_back(std::move(d));
    deleters_.clear();
}

void UploadBatch::reclaim(uint32_t frameSlot) {
    std::vector<std::function<void()>> deleters;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (frameSlot >= slots_.size()) {
            throw std::runtime_error("UploadBatch::reclaim: no such frame slot");
        }
        Slot& slot = slots_[frameSlot];
        recycle(slot.chunks);
        deleters.swap(slot.deleters);
    }
    // Outside the lock: a deleter may retire or copy something itself
    for (auto& d : deleters) d();
}

void UploadBatch::submitNow(CommandPool* commandPool) {
    if (!commandPool) {
        throw std::runtime_error("UploadBatch::submitNow needs a command pool");
    }
    std::vector<std::function<void()>> deleters;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (copies_.empty() && deleters_.empty()) return;
        auto imm = commandPool->beginImmediate();
        recordLocked(imm.cmd());
        imm.submit();
        recycle(open_);
        deleters.swap(deleters_);
    }
    for (auto& d : deleters) d();
}

void UploadBatch::clear() {
    std::vector<std::function<void()>> deleters;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        copies_.clear();
        pendingBytes_ = 0;
        open_.clear();
        free_.clear();
        deleters.swap(deleters_);
        for (auto& slot : slots_) {
            slot.chunks.clear();
            for (auto& d : slot.deleters) deleters.push_back(std::move(d));
            slot.deleters.clear();
        }
        capacity_ = 0;
    }
    for (auto& d : deleters) d();
}

} // namespace finevk
