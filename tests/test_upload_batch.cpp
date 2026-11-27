/**
 * @file test_upload_batch.cpp
 * @brief UploadBatch: copies staged between frames, recorded into one command buffer
 *
 * Proves that:
 *  - Recorded copies land, read back byte for byte, across several staging
 *    blocks and one larger than a block.
 *  - The caller's memory can be reused as soon as copy() returns.
 *  - Copies to one buffer land in the order they were made.
 *  - Retired deleters run when their frame slot is reclaimed, not before.
 *  - Staging memory is reused once reclaimed.
 *  - submitNow() lands the copies and runs the deleters.
 *  - RawMesh builds and updates through a batch, and an outgrown buffer is
 *    retired through it.
 *
 * Headless, so it needs no display.
 */

#include <finevk/finevk.hpp>

#include <cstdint>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <vector>

using namespace finevk;

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        std::cerr << "FAIL: " << what << "\n";
        ++failures;
    }
}

struct Ctx {
    InstancePtr instance;
    PhysicalDevice physicalDevice;  // LogicalDevice holds a raw pointer to this
    LogicalDevicePtr device;
};

BufferPtr gpuBuffer(Ctx& c, VkDeviceSize size) {
    return Buffer::create(c.device.get())
        .size(size)
        .usage(VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
               VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)
        .memoryUsage(MemoryUsage::GpuOnly)
        .build();
}

std::vector<uint8_t> readBack(Ctx& c, Buffer& src) {
    auto staging = Buffer::createStagingBuffer(c.device.get(), src.size());
    staging->map();
    {
        auto imm = c.device->defaultCommandPool()->beginImmediate();
        imm.cmd().copyBuffer(src, *staging, src.size());
        imm.submit();
    }
    std::vector<uint8_t> out(src.size());
    std::memcpy(out.data(), staging->mappedPtr(), out.size());
    return out;
}

std::vector<uint8_t> pattern(size_t n, uint8_t seed) {
    std::vector<uint8_t> v(n);
    for (size_t i = 0; i < n; ++i) v[i] = static_cast<uint8_t>(seed + i * 7 + (i >> 8));
    return v;
}

// Record whatever is pending as frame slot `slot` would, and wait for it
void recordAndWait(Ctx& c, UploadBatch& batch, uint32_t slot) {
    auto imm = c.device->defaultCommandPool()->beginImmediate();
    batch.record(imm.cmd(), slot);
    imm.submit();
}

void testCopiesLand(Ctx& c) {
    constexpr VkDeviceSize CHUNK = 64 * 1024;
    auto batch = UploadBatch::create(c.device.get(), 2, CHUNK);

    // Forty 5000-byte copies span several blocks; one copy is bigger than a block
    std::vector<BufferPtr> buffers;
    std::vector<std::vector<uint8_t>> expected;
    for (int i = 0; i < 40; ++i) {
        buffers.push_back(gpuBuffer(c, 5000));
        expected.push_back(pattern(5000, static_cast<uint8_t>(i)));
    }
    buffers.push_back(gpuBuffer(c, 3 * CHUNK));
    expected.push_back(pattern(3 * CHUNK, 99));

    for (size_t i = 0; i < buffers.size(); ++i) {
        std::vector<uint8_t> scratch = expected[i];
        batch->copy(*buffers[i], scratch.data(), scratch.size());
        std::fill(scratch.begin(), scratch.end(), 0xEE);  // reused straight away
    }
    check(batch->pendingCopies() == buffers.size(), "pending copy count");
    check(!batch->empty(), "batch with copies isn't empty");

    recordAndWait(c, *batch, 0);
    check(batch->empty(), "recording empties the batch");
    check(batch->pendingBytes() == 0, "no bytes pending after recording");

    for (size_t i = 0; i < buffers.size(); ++i) {
        check(readBack(c, *buffers[i]) == expected[i], "copied bytes read back");
    }
}

void testOrderWithinBuffer(Ctx& c) {
    auto batch = UploadBatch::create(c.device.get(), 2);
    auto buf = gpuBuffer(c, 4096);

    auto first = pattern(4096, 1);
    auto second = pattern(1024, 2);
    auto third = pattern(512, 3);
    batch->copy(*buf, first.data(), first.size());
    batch->copy(*buf, second.data(), second.size(), 1024);   // over part of the first
    batch->copy(*buf, third.data(), third.size(), 1536);     // over part of the second
    recordAndWait(c, *batch, 0);

    auto want = first;
    std::memcpy(want.data() + 1024, second.data(), second.size());
    std::memcpy(want.data() + 1536, third.data(), third.size());
    check(readBack(c, *buf) == want, "later copies to one buffer win");
}

void testRetireAndReuse(Ctx& c) {
    constexpr VkDeviceSize CHUNK = 64 * 1024;
    auto batch = UploadBatch::create(c.device.get(), 2, CHUNK);
    auto buf = gpuBuffer(c, 1000);
    auto data = pattern(1000, 5);

    int ran = 0;
    batch->copy(*buf, data.data(), data.size());
    batch->retire([&ran] { ++ran; });
    recordAndWait(c, *batch, 1);
    check(ran == 0, "a deleter waits for its slot to be reclaimed");
    batch->reclaim(0);
    check(ran == 0, "reclaiming another slot leaves it");
    batch->reclaim(1);
    check(ran == 1, "reclaiming its slot runs it");

    // A retirement alone still waits for the next frame
    batch->retire([&ran] { ++ran; });
    check(!batch->empty(), "a retirement alone keeps the batch busy");
    recordAndWait(c, *batch, 0);
    batch->reclaim(0);
    check(ran == 2, "a retirement with no copies runs on reclaim");

    // Staging memory comes back once reclaimed
    VkDeviceSize before = batch->stagingCapacity();
    for (int frame = 0; frame < 6; ++frame) {
        uint32_t slot = frame % 2;
        batch->reclaim(slot);
        batch->copy(*buf, data.data(), data.size());
        recordAndWait(c, *batch, slot);
    }
    check(batch->stagingCapacity() <= before + CHUNK, "staging memory is reused");
}

void testSubmitNow(Ctx& c) {
    auto batch = UploadBatch::create(c.device.get(), 2);
    auto buf = gpuBuffer(c, 2048);
    auto data = pattern(2048, 9);
    int ran = 0;
    batch->copy(*buf, data.data(), data.size());
    batch->retire([&ran] { ++ran; });
    batch->submitNow(c.device->defaultCommandPool());
    check(batch->empty(), "submitNow empties the batch");
    check(ran == 1, "submitNow runs the deleters");
    check(readBack(c, *buf) == data, "submitNow lands the copies");
}

void testRawMesh(Ctx& c) {
    auto batch = UploadBatch::create(c.device.get(), 2);

    struct V { float x, y, z, w; };
    std::vector<V> verts(100, V{1, 2, 3, 4});
    std::vector<uint16_t> idx(150, 7);

    VkVertexInputBindingDescription binding{0, sizeof(V), VK_VERTEX_INPUT_RATE_VERTEX};
    std::vector<VkVertexInputAttributeDescription> attrs{{0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0}};
    auto mesh = RawMesh::create(c.device.get())
        .vertexLayout(binding, attrs)
        .vertices(verts.data(), verts.size())
        .indices(idx.data(), idx.size())
        .reserveCapacity(1.5f)
        .build(*batch);
    check(mesh->indexCount() == 150, "built mesh keeps its index count");
    check(batch->pendingBytes() == verts.size() * sizeof(V) + idx.size() * sizeof(uint16_t),
          "build stages vertices and indices");
    recordAndWait(c, *batch, 0);

    // In place: nothing retired, both copies staged
    std::vector<V> fewer(80, V{5, 6, 7, 8});
    std::vector<uint16_t> fewerIdx(120, 3);
    check(mesh->canUpdateInPlace(fewer.size(), fewerIdx.size()), "fits in place");
    mesh->update(*batch, fewer.data(), fewer.size(), fewerIdx.data(), fewerIdx.size());
    check(batch->pendingCopies() == 2, "update in place stages two copies");
    check(mesh->indexCount() == 120, "update sets the index count");
    recordAndWait(c, *batch, 1);
    batch->reclaim(0);
    batch->reclaim(1);

    // Outgrown: the old buffers are retired through the batch, not destroyed
    Buffer* oldVertices = mesh->vertexBuffer();
    std::vector<V> more(1000, V{0, 0, 0, 0});
    std::vector<uint16_t> moreIdx(1500, 1);
    mesh->update(*batch, more.data(), more.size(), moreIdx.data(), moreIdx.size());
    check(mesh->vertexBuffer() != oldVertices, "outgrown vertex buffer replaced");
    check(batch->pendingCopies() == 2, "outgrown update stages two copies");
    recordAndWait(c, *batch, 0);
    batch->reclaim(0);
    check(batch->empty(), "retired buffers freed on reclaim");
}

}  // namespace

int main() {
    try {
        Ctx c;
        c.instance = Instance::create()
            .applicationName("UploadBatch Test")
            .headless()
            .enableValidation(true)
            .build();
        c.physicalDevice = c.instance->selectPhysicalDevice();
        c.device = c.physicalDevice.createLogicalDevice().build();

        testCopiesLand(c);
        testOrderWithinBuffer(c);
        testRetireAndReuse(c);
        testSubmitNow(c);
        testRawMesh(c);

        c.device->waitIdle();
    } catch (const std::exception& e) {
        std::cerr << "FAIL: exception: " << e.what() << "\n";
        return 1;
    }
    if (failures) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "test_upload_batch: all checks passed\n";
    return 0;
}
