#pragma once

#include "finevk/core/types.hpp"

#include <vulkan/vulkan.h>

#include <functional>
#include <memory>
#include <mutex>
#include <vector>

namespace finevk {

class LogicalDevice;
class Buffer;
class CommandBuffer;
class CommandPool;

/**
 * @brief Buffer uploads gathered up and recorded at the head of a frame
 *
 * A blocking upload (CommandPool::beginImmediate) submits and waits once per
 * copy. Behind frames in flight, each wait lasts until the GPU catches up, so
 * many small uploads a frame stall the CPU over and over. An UploadBatch
 * instead copies the data into staging memory at once, and records every copy
 * gathered since the last frame into that frame's own command buffer, before
 * its render pass: no extra submits and no fences.
 *
 * The staging memory a frame's copies came from is kept until that frame slot
 * comes round again (reclaim()), when the slot's fence proves the GPU is done.
 *
 * Usage (SimpleRenderer does this itself, see SimpleRenderer::uploadBatch()):
 * @code
 *   batch->copy(*vertexBuffer, vertices, bytes);   // any time between frames
 *   // per frame, after the slot's fence wait, with the command buffer begun:
 *   batch->reclaim(slot);
 *   batch->record(cmd, slot);
 * @endcode
 *
 * Contract: a destination buffer must stay alive until the frame that records
 * its copies has finished. Retire such buffers with retire() (or a
 * RenderSurface's deferDelete, which routes through here while copies are
 * pending), never by destroying them directly.
 *
 * Copies wait for everything submitted earlier on the queue, so a buffer the
 * last frame is still drawing from can be overwritten in place. Two copies to
 * one buffer in a batch land in the order they were made. Thread-safe.
 */
class UploadBatch {
public:
    /**
     * @param device Device the staging memory is allocated on
     * @param frameSlots Number of frame slots (frames in flight)
     * @param chunkSize Size of each staging block; a larger copy gets a block of its own
     */
    static UploadBatchPtr create(LogicalDevice* device, uint32_t frameSlots,
                                 VkDeviceSize chunkSize = 8 * 1024 * 1024);
    static UploadBatchPtr create(LogicalDevice& device, uint32_t frameSlots,
                                 VkDeviceSize chunkSize = 8 * 1024 * 1024) {
        return create(&device, frameSlots, chunkSize);
    }
    static UploadBatchPtr create(const LogicalDevicePtr& device, uint32_t frameSlots,
                                 VkDeviceSize chunkSize = 8 * 1024 * 1024) {
        return create(device.get(), frameSlots, chunkSize);
    }

    ~UploadBatch();

    UploadBatch(const UploadBatch&) = delete;
    UploadBatch& operator=(const UploadBatch&) = delete;

    /**
     * @brief Copy size bytes into dst at dstOffset, before the next frame draws
     *
     * The data is copied to staging memory now, so the caller's memory may be
     * reused as soon as this returns. dst needs VK_BUFFER_USAGE_TRANSFER_DST_BIT.
     */
    void copy(Buffer& dst, const void* data, VkDeviceSize size, VkDeviceSize dstOffset = 0);

    /**
     * @brief Run deleter once the frame that records the pending copies is done
     *
     * For anything a pending copy writes to, or a frame in flight still reads.
     */
    void retire(std::function<void()> deleter);

    /// True when no copies or retirements are waiting to be recorded
    bool empty() const;

    /// Copies waiting to be recorded
    size_t pendingCopies() const;

    /// Bytes waiting to be recorded
    VkDeviceSize pendingBytes() const;

    /**
     * @brief Record the pending copies into cmd, outside any render pass
     *
     * Framed by barriers: the copies wait for all earlier work on the queue,
     * and all later work waits for the copies. The staging memory and the
     * retirements go with frameSlot until reclaim(frameSlot).
     */
    void record(CommandBuffer& cmd, uint32_t frameSlot);

    /**
     * @brief The GPU is done with frameSlot's last frame: free what it held
     *
     * Call after waiting on the slot's fence and before record() for the slot.
     */
    void reclaim(uint32_t frameSlot);

    /**
     * @brief Submit the pending copies now and wait for them
     *
     * For when no frame is coming to record them (a minimized window).
     */
    void submitNow(CommandPool* commandPool);
    void submitNow(CommandPool& commandPool) { submitNow(&commandPool); }
    void submitNow(const CommandPoolPtr& commandPool) { submitNow(commandPool.get()); }

    /**
     * @brief Free everything, pending copies dropped
     *
     * Only once the GPU is idle (at shutdown).
     */
    void clear();

    /// Staging memory allocated, in use or not
    VkDeviceSize stagingCapacity() const;

private:
    UploadBatch() = default;

    struct Chunk {
        BufferPtr buffer;
        VkDeviceSize used = 0;
    };

    struct PendingCopy {
        Buffer* src;
        Buffer* dst;
        VkBufferCopy region;
    };

    struct Slot {
        std::vector<Chunk> chunks;
        std::vector<std::function<void()>> deleters;
    };

    Chunk takeChunk(VkDeviceSize size);
    void recycle(std::vector<Chunk>& chunks);
    void recordLocked(CommandBuffer& cmd);

    LogicalDevice* device_ = nullptr;
    VkDeviceSize chunkSize_ = 0;

    mutable std::mutex mutex_;
    std::vector<Chunk> open_;           ///< Filled since the last record(); the last one is current
    std::vector<Chunk> free_;
    std::vector<PendingCopy> copies_;
    std::vector<std::function<void()>> deleters_;
    std::vector<Slot> slots_;
    VkDeviceSize pendingBytes_ = 0;
    VkDeviceSize capacity_ = 0;
};

} // namespace finevk
